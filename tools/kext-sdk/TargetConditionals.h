// SPDX-License-Identifier: MIT
/*
 * <TargetConditionals.h> for the exported nami-kext-sdk (SYS-48). XNU's sources do not contain this header; a kernel build
 * takes Apple's from the macOS SDK, which must not be redistributed. This is our own. A kext is always built for arm64 iOS
 * (tools/mk-nami-kext.py), and clang predefines most of these macros for that target.
 */
#ifndef __TARGETCONDITIONALS__
#define __TARGETCONDITIONALS__

#ifndef TARGET_OS_MAC
#define TARGET_OS_MAC           1
#endif
#ifndef TARGET_OS_OSX
#define TARGET_OS_OSX           0
#endif
#ifndef TARGET_OS_IPHONE
#define TARGET_OS_IPHONE        1
#endif
#ifndef TARGET_OS_IOS
#define TARGET_OS_IOS           1
#endif
#ifndef TARGET_OS_TV
#define TARGET_OS_TV            0
#endif
#ifndef TARGET_OS_WATCH
#define TARGET_OS_WATCH         0
#endif
#ifndef TARGET_OS_VISION
#define TARGET_OS_VISION        0
#endif
#ifndef TARGET_OS_BRIDGE
#define TARGET_OS_BRIDGE        0
#endif
#ifndef TARGET_OS_MACCATALYST
#define TARGET_OS_MACCATALYST   0
#endif
#ifndef TARGET_OS_DRIVERKIT
#define TARGET_OS_DRIVERKIT     0
#endif
#ifndef TARGET_OS_SIMULATOR
#define TARGET_OS_SIMULATOR     0
#endif
#ifndef TARGET_OS_EMBEDDED
#define TARGET_OS_EMBEDDED      1
#endif
#ifndef TARGET_CPU_ARM64
#define TARGET_CPU_ARM64        1
#endif
#ifndef TARGET_CPU_X86_64
#define TARGET_CPU_X86_64       0
#endif
#ifndef TARGET_RT_LITTLE_ENDIAN
#define TARGET_RT_LITTLE_ENDIAN 1
#endif
#ifndef TARGET_RT_BIG_ENDIAN
#define TARGET_RT_BIG_ENDIAN    0
#endif
#ifndef TARGET_RT_64_BIT
#define TARGET_RT_64_BIT        1
#endif

#endif /* __TARGETCONDITIONALS__ */
