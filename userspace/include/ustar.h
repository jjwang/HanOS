/**-----------------------------------------------------------------------------

 @file    ustar.h
 @brief   Locate files in the boot ustar archive

 @details
 @verbatim

   Enables userspace servers to parse the raw initrd archive the kernel maps
   into their address space.

 @endverbatim

 **-----------------------------------------------------------------------------
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Find a regular file by path. The returned data points into the archive. */
bool ustar_find(const void *base, uint64_t size, const char *path,
                const uint8_t **data, uint64_t *len);
