/**-----------------------------------------------------------------------------

 @file    evdev_ascii.h
 @brief   Evdev keycode to ASCII mapping shared by the shell and clients.

 **-----------------------------------------------------------------------------
 */
#ifndef HANOS_EVDEV_ASCII_H
#define HANOS_EVDEV_ASCII_H

#include <stdint.h>

static const char evdev_ascii_tbl[128][2] = {
    { 0, 0 }, { 27, 0 }, { '1', '!' }, { '2', '@' }, { '3', '#' },
    { '4', '$' }, { '5', '%' }, { '6', '^' }, { '7', '&' }, { '8', '*' },
    { '9', '(' }, { '0', ')' }, { '-', '_' }, { '=', '+' }, { '\b', 0 },
    { '\t', 0 }, { 'q', 'Q' }, { 'w', 'W' }, { 'e', 'E' }, { 'r', 'R' },
    { 't', 'T' }, { 'y', 'Y' }, { 'u', 'U' }, { 'i', 'I' }, { 'o', 'O' },
    { 'p', 'P' }, { '[', '{' }, { ']', '}' }, { '\n', 0 }, { 0, 0 },
    { 'a', 'A' }, { 's', 'S' }, { 'd', 'D' }, { 'f', 'F' }, { 'g', 'G' },
    { 'h', 'H' }, { 'j', 'J' }, { 'k', 'K' }, { 'l', 'L' }, { ';', ':' },
    { '\'', '"' }, { '`', '~' }, { 0, 0 }, { '\\', '|' }, { 'z', 'Z' },
    { 'x', 'X' }, { 'c', 'C' }, { 'v', 'V' }, { 'b', 'B' }, { 'n', 'N' },
    { 'm', 'M' }, { ',', '<' }, { '.', '>' }, { '/', '?' }, { 0, 0 },
    { '*', 0 }, { 0, 0 }, { ' ', 0 }, { 0, 0 }, { 0, 0 },
    { 0, 0 }, { 0, 0 }, { 0, 0 }, { 0, 0 }, { 0, 0 },
    { 0, 0 }, { 0, 0 }, { 0, 0 }, { 0, 0 }, { 0, 0 },
    { 0, 0 }, { 0, 0 }, { 0, 0 }, { 0, 0 }, { 0, 0 },
    { 0, 0 }, { 0, 0 }, { 0, 0 }, { 0, 0 }, { 0, 0 },
    { 0, 0 }, { 0, 0 }, { 0, 0 }, { 0, 0 }, { 0, 0 },
    { 0, 0 }, { 0, 0 }, { 0, 0 }, { 0, 0 }, { 0, 0 },
    { 0, 0 }, { 0, 0 }, { 0, 0 }, { 0, 0 }, { 0, 0 },
    { 0, 0 }, { 0, 0 }, { 0, 0 }, { 0, 0 }, { 0, 0 },
    { 0, 0 }, { 0, 0 }, { 0, 0 }, { 0, 0 }, { 0, 0 },
    { 0, 0 }, { 0, 0 }, { 0, 0 }, { 0, 0 }, { 0, 0 },
    { 0, 0 }, { 0, 0 }, { 0, 0 }, { 0, 0 }, { 0, 0 },
    { 0, 0 }, { 0, 0 }, { 0, 0 }, { 0, 0 }, { 0, 0 },
    { 0, 0 }, { 0, 0 }, { 0, 0 }, { 0, 0 }, { 0, 0 },
    { 0, 0 }, { 0, 0 }, { 0, 0 },
};

static inline int evdev_key_ascii(uint32_t code, int shift, int ctrl)
{
    if (code >= 128)
        return 0;
    char base = evdev_ascii_tbl[code][0];

    if (ctrl && base >= 'a' && base <= 'z')
        return base - 'a' + 1;
    if (shift && evdev_ascii_tbl[code][1])
        return (unsigned char) evdev_ascii_tbl[code][1];
    return (unsigned char) base;
}

static inline uint32_t ascii_evdev_key(uint8_t ch, int *shift, int *ctrl)
{
    *shift = 0;
    *ctrl = 0;
    if (ch == '\r')
        ch = '\n';
    if (ch == 0x7f)
        ch = '\b';
    if (ch >= 1 && ch <= 26 && ch != '\b' && ch != '\t' && ch != '\n') {
        *ctrl = 1;
        ch = (uint8_t) ('a' + ch - 1);
    }
    for (uint32_t code = 1; code < 128; code++) {
        if (evdev_ascii_tbl[code][0] == (char) ch) {
            *shift = 0;
            return code;
        }
        if (evdev_ascii_tbl[code][1] == (char) ch) {
            *shift = 1;
            return code;
        }
    }
    return 0;
}

#endif
