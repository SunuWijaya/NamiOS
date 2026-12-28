/*
 * nami_vfs_compat.h — NamiOS VFS compatibility hooks and syscall helpers
 * extracted out of bsd/vfs/vfs_syscalls.c (SYS-42).
 */
#ifndef _NAMI_VFS_COMPAT_H_
#define _NAMI_VFS_COMPAT_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(ARM64_BOARD_CONFIG_NAMI)

#define NAMI_VFS_LINKAGE

/* Internal helpers in bsd/vfs/vfs_syscalls.c shared with nami_vfs_compat.c */
int open1at(vfs_context_t ctx, struct nameidata *ndp, int uflags,
    struct vnode_attr *vap, fp_initfn_t fp_init, void *initarg, int32_t *retval,
    int dirfd, int authfd);
int symlinkat_internal(vfs_context_t ctx, user_addr_t path_data, int fd,
    user_addr_t link, enum uio_seg segflg);
int unlink1(vfs_context_t ctx, vnode_t start_dvp, user_addr_t path_arg,
    enum uio_seg segflg, int unlink_flags);
int chflags1(vnode_t vp, int flags, vfs_context_t ctx);
int truncate_validate_common(proc_t p, off_t length);
int truncate_internal(vnode_t vp, off_t length, kauth_cred_t cred,
    vfs_context_t ctx, boolean_t need_auth);
int renameat_internal(vfs_context_t ctx, int fromfd, user_addr_t from,
    int tofd, user_addr_t to, int segflg, u_int uflags);
int mkdir1at(vfs_context_t ctx, user_addr_t path, struct vnode_attr *vap, int fd,
    enum uio_seg segflg);
int rmdirat_internal(vfs_context_t ctx, int fd, user_addr_t dirpath,
    enum uio_seg segflg, int unlink_flags);
int fsctl_internal(proc_t p, vnode_t *arg_vp, u_long cmd, user_addr_t udata,
    u_long options, vfs_context_t ctx);

/* NamiOS VFS hooks called from bsd/vfs/vfs_syscalls.c */
int nami_vfs_openat_compat(vfs_context_t ctx, struct nameidata *ndp,
    user_addr_t path, int flags, int cmode, struct vnode_attr *vap, int *retval);
int sweet_rename_swap(vfs_context_t ctx, int fromfd, user_addr_t from,
    int tofd, user_addr_t to, u_int flags);
bool sweet_dsc_redirect_stat(user_addr_t path, char *out, size_t outlen);

#if CONFIG_PROTECT
uint32_t sweet_cp_emul_visflags(mount_t mp);
#else
#define sweet_cp_emul_visflags(mp) 0u
#endif

#else /* !ARM64_BOARD_CONFIG_NAMI */

#define NAMI_VFS_LINKAGE static
#define sweet_cp_emul_visflags(mp) 0u

#endif /* ARM64_BOARD_CONFIG_NAMI */

#endif /* _NAMI_VFS_COMPAT_H_ */
