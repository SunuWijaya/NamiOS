/*
 * sweet_vfs_compat.c — HFS+ / iOS 27 VFS compatibility helpers for SWEET (Pixel 5 SM7250).
 *
 * Adapted from Project Relish / ios-guacamole (coreycusick, APSL-2.0):
 *   - sweet_rename_swap(): 3-step RENAME_EXCL fallback when a filesystem (sweet_hfs)
 *     returns ENOTSUP for RENAME_SWAP (needed by usermanagerd persona.kb/usersession.kb
 *     atomic writes, dirs_cleaner, containermanagerd, and PosterFoundation/PosterKit).
 *   - sweet_cp_emul_*(): non-root MNT_CPROTECT + per-file data protection class emulation
 *     (stored in xattr com.apple.sweet.cpclass, default class D = NSFileProtectionNone)
 *     so non-root iOS 27 daemons (PosterBoard, SpringBoard) see NSURLFileProtectionNone
 *     while root (keybagd MKB_INIT) continues to see an unencrypted volume.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/namei.h>
#include <sys/filedesc.h>
#include <sys/file_internal.h>
#include <sys/stat.h>
#include <sys/vnode_internal.h>
#include <sys/mount_internal.h>
#include <sys/proc_internal.h>
#include <sys/kauth.h>
#include <sys/uio_internal.h>
#include <sys/mman_private.h>
#include <sys/sysproto.h>
#include <sys/fsctl.h>
#include <sys/xattr.h>
#include <sys/fcntl.h>
#include <sys/stdio.h>
#include <security/audit/audit.h>
#include <bsm/audit_kevents.h>
#if CONFIG_MACF
#include <security/mac.h>
#include <security/mac_framework.h>
#endif
#include <kern/kalloc.h>
#include <libkern/OSAtomic.h>
#include <pexpert/pexpert.h>
#include "nami_vfs_compat.h"

#if CONFIG_PROTECT
#include <sys/cprotect.h>
#include <sys/content_protection.h>
#endif

extern bool sweet_dsc_redirect(user_addr_t path, int flags, char *out, size_t outlen);
extern void sweet_dsc_result(const char *path, int error);
extern bool sweet_mg_stale(user_addr_t path, int flags);

/*
 * Returns 0 or positive errno if openat_internal() should finish immediately
 * with that error; returns -1 to fall through to the normal lookup/open.
 */
int
nami_vfs_openat_compat(vfs_context_t ctx, struct nameidata *ndp,
    user_addr_t path, int flags, int cmode, struct vnode_attr *vap, int *retval)
{
	char alt[160];

	if (sweet_mg_stale(path, flags)) {
		return ENOENT;
	}
	if (sweet_dsc_redirect(path, flags, alt, sizeof(alt))) {
		NDINIT(ndp, LOOKUP, OP_OPEN, FOLLOW | AUDITVNPATH1,
		    UIO_SYSSPACE, CAST_USER_ADDR_T(alt), ctx);
		int error = open1at(ctx, ndp, flags, vap, NULL, NULL, retval,
		    AT_FDCWD, AUTH_OPEN_NOAUTHFD);
		sweet_dsc_result(alt, error);
		if (error == 0) {
			return 0;
		}
		VATTR_INIT(vap);
		VATTR_SET(vap, va_mode, cmode & ACCESSPERMS);
	}
	return -1;
}

int
sweet_rename_swap(vfs_context_t ctx, int fromfd, user_addr_t from,
    int tofd, user_addr_t to, u_int flags)
{
	uint32_t on = 1;
	(void)PE_parse_boot_argn("sweetswap", &on, sizeof(on));
	if (!on) {
		return ENOTSUP;
	}

	static volatile SInt32 seq;
	char *buf = kalloc_data(3 * MAXPATHLEN, Z_WAITOK | Z_ZERO);
	if (buf == NULL) {
		return ENOMEM;
	}
	char *f = buf;
	char *t = buf + MAXPATHLEN;
	char *tmp = buf + 2 * MAXPATHLEN;
	size_t n = 0;

	int error = copyinstr(from, f, MAXPATHLEN, &n);
	if (error == 0) {
		error = copyinstr(to, t, MAXPATHLEN, &n);
	}
	if (error == 0) {
		size_t tl = strlen(t);
		while (tl > 1 && t[tl - 1] == '/') {
			t[--tl] = 0;
		}
		if (snprintf(tmp, MAXPATHLEN, "%s.sweetswap-%d-%u", t,
		    proc_selfpid(), (unsigned)OSIncrementAtomic(&seq)) >= MAXPATHLEN) {
			error = ENAMETOOLONG;
		}
	}

	u_int ex = flags | RENAME_EXCL;
	if (error == 0) {
		error = renameat_internal(ctx, tofd, CAST_USER_ADDR_T(t),
		    tofd, CAST_USER_ADDR_T(tmp), UIO_SYSSPACE, ex);
	}
	if (error == 0) {
		error = renameat_internal(ctx, fromfd, CAST_USER_ADDR_T(f),
		    tofd, CAST_USER_ADDR_T(t), UIO_SYSSPACE, ex);
		if (error != 0) {
			(void)renameat_internal(ctx, tofd, CAST_USER_ADDR_T(tmp),
			    tofd, CAST_USER_ADDR_T(t), UIO_SYSSPACE, ex);
		} else {
			error = renameat_internal(ctx, tofd, CAST_USER_ADDR_T(tmp),
			    fromfd, CAST_USER_ADDR_T(f), UIO_SYSSPACE, ex);
			if (error != 0) {
				(void)renameat_internal(ctx, tofd, CAST_USER_ADDR_T(t),
				    fromfd, CAST_USER_ADDR_T(f), UIO_SYSSPACE, ex);
				(void)renameat_internal(ctx, tofd, CAST_USER_ADDR_T(tmp),
				    tofd, CAST_USER_ADDR_T(t), UIO_SYSSPACE, ex);
			}
		}
	}
	kfree_data(buf, 3 * MAXPATHLEN);
	return error;
}

#if CONFIG_PROTECT
#define SWEET_CP_XATTR "com.apple.sweet.cpclass"

uint32_t sweet_cp_emul_visflags(mount_t mp);
void sweet_cp_emul_getattr(vnode_t vp, struct vnode_attr *vap, vfs_context_t ctx);
int sweet_cp_emul_setattr(vnode_t vp, struct vnode_attr *vap, vfs_context_t ctx);
void sweet_cp_emul_setattr_done(struct vnode_attr *vap);

uint32_t
sweet_cp_emul_visflags(mount_t mp)
{
	if (mp == NULL || (mp->mnt_flag & MNT_CPROTECT) != 0) {
		return 0;
	}
	uint32_t on = 1;
	(void)PE_parse_boot_argn("sweetcpemul", &on, sizeof(on));
	if (!on) {
		return 0;
	}
	/* Root (keybagd MKB_INIT, etc.) must keep seeing an unencrypted volume. */
	kauth_cred_t cred = kauth_cred_get();
	if (cred == NULL || kauth_cred_getuid(cred) == 0) {
		return 0;
	}
	char name[MFSNAMELEN];
	vfs_name(mp, name);
	if (strncmp(name, "hfs", MFSNAMELEN) == 0 || strncmp(name, "apfs", MFSNAMELEN) == 0) {
		return MNT_CPROTECT;
	}
	return 0;
}

static int
sweet_cp_emul_vnode(vnode_t vp)
{
	if (vp == NULL || !(vnode_isreg(vp) || vnode_isdir(vp))) {
		return 0;
	}
	mount_t mp = vnode_mount(vp);
	if (sweet_cp_emul_visflags(mp) == 0) {
		return 0;
	}
	/* APFS (sweet_apfs) stores protection class natively in its inode; only emulate via xattr on HFS+. */
	char name[MFSNAMELEN];
	vfs_name(mp, name);
	return strncmp(name, "hfs", MFSNAMELEN) == 0;
}

void
sweet_cp_emul_getattr(vnode_t vp, struct vnode_attr *vap, vfs_context_t ctx)
{
	if (!VATTR_IS_ACTIVE(vap, va_dataprotect_class) ||
	    VATTR_IS_SUPPORTED(vap, va_dataprotect_class) ||
	    !sweet_cp_emul_vnode(vp)) {
		return;
	}
	uint8_t b = 0;
	size_t got = 0;
	uint32_t cls = PROTECTION_CLASS_D;
	uio_t uio = uio_create(1, 0, UIO_SYSSPACE, UIO_READ);
	if (uio != NULL) {
		uio_addiov(uio, CAST_USER_ADDR_T(&b), sizeof(b));
		if (vn_getxattr(vp, SWEET_CP_XATTR, uio, &got, XATTR_NOSECURITY, ctx) == 0 &&
		    got == 1 && cp_is_valid_class(vnode_isdir(vp), b)) {
			cls = b;
		}
		uio_free(uio);
	}
	vap->va_dataprotect_class = cls;
	VATTR_SET_SUPPORTED(vap, va_dataprotect_class);
}

int
sweet_cp_emul_setattr(vnode_t vp, struct vnode_attr *vap, vfs_context_t ctx)
{
	if (!VATTR_IS_ACTIVE(vap, va_dataprotect_class) || !sweet_cp_emul_vnode(vp)) {
		return 0;
	}
	uint8_t b = (uint8_t)(vap->va_dataprotect_class & 0x1f);
	VATTR_CLEAR_ACTIVE(vap, va_dataprotect_class);
	if (cp_is_valid_class(vnode_isdir(vp), b)) {
		uio_t uio = uio_create(1, 0, UIO_SYSSPACE, UIO_WRITE);
		if (uio != NULL) {
			uio_addiov(uio, CAST_USER_ADDR_T(&b), sizeof(b));
			(void)vn_setxattr(vp, SWEET_CP_XATTR, uio, XATTR_NOSECURITY, ctx);
			uio_free(uio);
		}
	}
	return 1;
}

void
sweet_cp_emul_setattr_done(struct vnode_attr *vap)
{
	VATTR_SET_ACTIVE(vap, va_dataprotect_class);
	VATTR_SET_SUPPORTED(vap, va_dataprotect_class);
}
#endif /* CONFIG_PROTECT */

/*
 * iOS 27 BSD VFS syscalls added on top of xnu-12377.121.6.
 */
int
fchflagsat(__unused proc_t p, struct fchflagsat_args *uap, __unused int32_t *retval)
{
	vnode_t vp;
	vfs_context_t ctx = vfs_context_current();
	int error, follow;
	struct nameidata nd;
	uint32_t wantparent = 0;

	if (uap->flag & ~(AT_SYMLINK_NOFOLLOW | AT_SYMLINK_NOFOLLOW_ANY | AT_RESOLVE_BENEATH | AT_UNIQUE)) {
		return EINVAL;
	}
#if CONFIG_FILE_LEASES
	wantparent = WANTPARENT;
#endif
	AUDIT_ARG(fd, uap->fd);
	AUDIT_ARG(fflags, uap->flags);
	follow = (uap->flag & (AT_SYMLINK_NOFOLLOW | AT_SYMLINK_NOFOLLOW_ANY)) ? NOFOLLOW : FOLLOW;
	NDINIT(&nd, LOOKUP, OP_SETATTR, follow | AUDITVNPATH1 | wantparent,
	    UIO_USERSPACE, uap->path, ctx);
	if (uap->flag & AT_SYMLINK_NOFOLLOW_ANY) {
		nd.ni_flag |= NAMEI_NOFOLLOW_ANY;
	}
	if (uap->flag & AT_RESOLVE_BENEATH) {
		nd.ni_flag |= NAMEI_RESOLVE_BENEATH;
	}
	if (uap->flag & AT_UNIQUE) {
		nd.ni_flag |= NAMEI_UNIQUE;
	}
	error = nameiat(&nd, uap->fd);
	if (error) {
		return error;
	}
	vp = nd.ni_vp;
#if CONFIG_FILE_LEASES
	vnode_breakdirlease(nd.ni_dvp, false, O_WRONLY);
	vnode_put(nd.ni_dvp);
#endif
	nameidone(&nd);
	return chflags1(vp, uap->flags, ctx);
}

int
guarded_ftruncate_np(proc_t p, struct guarded_ftruncate_np_args *uap, int32_t *retval)
{
	guardid_t uguard;
	vnode_t vp = NULLVP;
	struct fileproc *fp;
	bool need_vnode_put = false;
	int error;

	AUDIT_ARG(fd, uap->fd);
	if ((error = copyin(uap->guard, &uguard, sizeof(uguard))) != 0) {
		return error;
	}
	if ((error = truncate_validate_common(p, uap->length))) {
		return error;
	}
	if ((error = fp_lookup_guarded(p, uap->fd, uguard, &fp, 0))) {
		return error;
	}

	switch (FILEGLOB_DTYPE(fp->fp_glob)) {
	case DTYPE_PSXSHM:
		error = pshm_truncate(p, fp, uap->fd, uap->length, retval);
		goto out;
	case DTYPE_VNODE:
		break;
	default:
		error = EINVAL;
		goto out;
	}

	vp = (vnode_t)fp_get_data(fp);

	if ((fp->fp_glob->fg_flag & FWRITE) == 0) {
		AUDIT_ARG(vnpath_withref, vp, ARG_VNODE1);
		error = EINVAL;
		goto out;
	}

	if ((error = vnode_getwithref(vp)) != 0) {
		goto out;
	}
	need_vnode_put = true;

	if (vnode_islnk(vp)) {
		error = EINVAL;
		goto out;
	}

	if (vnode_isappendonly(vp)) {
		error = EPERM;
		goto out;
	}

	AUDIT_ARG(vnpath, vp, ARG_VNODE1);

	error = truncate_internal(vp, uap->length, fp->fp_glob->fg_cred,
	    vfs_context_current(), false);
	if (!error) {
		fp->fp_glob->fg_flag |= FWASWRITTEN;
	}

out:
	if (vp && need_vnode_put) {
		vnode_put(vp);
	}

	file_drop(uap->fd);
	return error;
}

int
getumask(proc_t p, __unused struct getumask_args *uap, int32_t *retval)
{
	proc_fdlock(p);
	*retval = p->p_fd.fd_cmask;
	proc_fdunlock(p);
	return 0;
}

int
fsctlat(proc_t p, struct fsctlat_args *uap, __unused int32_t *retval)
{
	int error;
	struct nameidata nd;
	unsigned int nameiflags;
	vnode_t vp = NULL;
	vfs_context_t ctx = vfs_context_current();

	AUDIT_ARG(cmd, (int)uap->cmd);
	AUDIT_ARG(value32, uap->options);
	nameiflags = 0;
	if (uap->cmd == FSIOC_FD_ONLY_OPEN_ONCE) {
		return EINVAL;
	}
	if ((uap->options & (FSOPT_NOFOLLOW | FSOPT_NOFOLLOW_ANY)) == 0) {
		nameiflags |= FOLLOW;
	}
	if (uap->cmd == FSIOC_FIRMLINK_CTL) {
		nameiflags |= (CN_FIRMLINK_NOFOLLOW | NOCACHE);
	}
	NDINIT(&nd, LOOKUP, OP_FSCTL, nameiflags | AUDITVNPATH1,
	    UIO_USERSPACE, uap->path, ctx);
	if (uap->options & FSOPT_NOFOLLOW_ANY) {
		nd.ni_flag |= NAMEI_NOFOLLOW_ANY;
	}
	if (uap->options & FSOPT_UNIQUE) {
		nd.ni_flag |= NAMEI_UNIQUE;
	}

	if ((error = nameiat(&nd, uap->fd))) {
		goto done;
	}
	vp = nd.ni_vp;
	nameidone(&nd);

#if CONFIG_MACF
	error = mac_mount_check_fsctl(ctx, vnode_mount(vp), uap->cmd);
	if (error) {
		goto done;
	}
#endif

	error = fsctl_internal(p, &vp, uap->cmd, (user_addr_t)uap->data, uap->options, ctx);

done:
	if (vp) {
		vnode_put(vp);
	}
	return error;
}

/*
 * Kernel-internal VFS helpers exported to NamiOS core and drop-in kexts
 * (NAMI_KPI_ABI_VERSION = 1: preserve exact sweet_vfs_* symbol names).
 */
int sweet_vfs_mkdir(const char *path, int mode);
int sweet_vfs_symlink(const char *target, const char *link);
int sweet_vfs_unlink(const char *path);
int sweet_vfs_rename(const char *from, const char *to);
int sweet_vfs_rmdir(const char *path);

int
sweet_vfs_mkdir(const char *path, int mode)
{
	struct vnode_attr va;
	VATTR_INIT(&va);
	VATTR_SET(&va, va_mode, (mode & ACCESSPERMS) & ~0);
	return mkdir1at(vfs_context_kernel(), CAST_USER_ADDR_T(path), &va, AT_FDCWD, UIO_SYSSPACE);
}

int
sweet_vfs_symlink(const char *target, const char *link)
{
	return symlinkat_internal(vfs_context_kernel(), CAST_USER_ADDR_T(target), AT_FDCWD,
	           CAST_USER_ADDR_T(link), UIO_SYSSPACE);
}

int
sweet_vfs_unlink(const char *path)
{
	return unlink1(vfs_context_kernel(), NULLVP, CAST_USER_ADDR_T(path), UIO_SYSSPACE, 0);
}

int
sweet_vfs_rename(const char *from, const char *to)
{
	return renameat_internal(vfs_context_kernel(), AT_FDCWD, CAST_USER_ADDR_T(from),
	           AT_FDCWD, CAST_USER_ADDR_T(to), UIO_SYSSPACE, RENAME_NOFOLLOW_ANY);
}

int
sweet_vfs_rmdir(const char *path)
{
	return rmdirat_internal(vfs_context_kernel(), AT_FDCWD, CAST_USER_ADDR_T(path),
	           UIO_SYSSPACE, 0);
}
