/**-----------------------------------------------------------------------------

 @file    ustar.c
 @brief   Locate files in the boot ustar archive

 **-----------------------------------------------------------------------------
 */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <ustar.h>

#define USTAR_BLOCK     512
#define USTAR_NAME_OFF  0
#define USTAR_NAME_LEN  100
#define USTAR_SIZE_OFF  124
#define USTAR_SIZE_LEN  12
#define USTAR_TYPE_OFF  156
#define USTAR_MAGIC_OFF 257
#define USTAR_TYPE_FILE '0'

static uint64_t oct2bin(const uint8_t *p, uint64_t n)
{
    uint64_t v = 0;

    while (n-- > 0 && *p >= '0' && *p <= '7') {
        v = v * 8 + (uint64_t) (*p - '0');
        p++;
    }
    return v;
}

static bool name_matches(const uint8_t *name, uint64_t name_len,
                         const char *path)
{
    while (name_len > 0 && name[name_len - 1] == '\0')
        name_len--;
    if (name_len >= 2 && name[0] == '.' && name[1] == '/') {
        name += 2;
        name_len -= 2;
    }
    while (name_len > 0 && name[0] == '/') {
        name++;
        name_len--;
    }
    while (path[0] == '/')
        path++;
    return (uint64_t) strlen(path) == name_len
        && memcmp(name, path, name_len) == 0;
}

bool ustar_find(const void *base, uint64_t size, const char *path,
                const uint8_t **data, uint64_t *len)
{
    const uint8_t *p = (const uint8_t *) base;

    if (p == NULL || path == NULL)
        return false;

    uint64_t off = 0;

    while (off + USTAR_BLOCK <= size
           && memcmp(p + off + USTAR_MAGIC_OFF, "ustar", 5) == 0) {
        uint64_t fsize = oct2bin(p + off + USTAR_SIZE_OFF, USTAR_SIZE_LEN);
        uint8_t type = p[off + USTAR_TYPE_OFF];

        if ((type == USTAR_TYPE_FILE || type == '\0')
            && name_matches(p + off + USTAR_NAME_OFF, USTAR_NAME_LEN, path)) {
            if (off + USTAR_BLOCK + fsize > size)
                return false;
            if (data != NULL)
                *data = p + off + USTAR_BLOCK;
            if (len != NULL)
                *len = fsize;
            return true;
        }
        off += USTAR_BLOCK
            + ((fsize + USTAR_BLOCK - 1) & ~(uint64_t) (USTAR_BLOCK - 1));
    }
    return false;
}
