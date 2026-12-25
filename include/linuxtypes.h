#ifdef __linux__
#include <linux/types.h>
#else
#ifndef _UAPI_DVBDMX_H_
#define _UAPI_DVBDMX_H_		/* FreeBSD */
#endif
#ifndef LINUX_TYPES_ADDED
#define LINUX_TYPES_ADDED
#include <stdint.h>
#include <sys/types.h>
typedef uint64_t __u64;
typedef uint32_t __u32;
typedef uint16_t __u16;
typedef uint8_t __u8;
typedef int8_t __s8;
typedef int16_t __s16;
typedef int32_t __s32;
typedef int64_t __s64;
#endif
#endif
