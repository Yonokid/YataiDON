// iconv from code page 932 (Shift-JIS) to UTF-8 and nothing else: newlib ships the header but no converter.
#include <errno.h>
#include <iconv.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>

#include "cp932_table.h"

static int cp932_to_utf8;

iconv_t iconv_open(const char* to, const char* from) {
    const int to_utf8 = strcasecmp(to, "UTF-8") == 0 || strcasecmp(to, "UTF8") == 0;
    const int from_sjis = strcasecmp(from, "CP932") == 0 || strcasecmp(from, "SHIFT_JIS") == 0 ||
                          strcasecmp(from, "SHIFT-JIS") == 0 || strcasecmp(from, "SJIS") == 0 ||
                          strcasecmp(from, "WINDOWS-31J") == 0;
    if (!to_utf8 || !from_sjis) {
        errno = EINVAL;
        return (iconv_t)-1;
    }
    return (iconv_t)&cp932_to_utf8;
}

int iconv_close(iconv_t cd) {
    return cd == (iconv_t)&cp932_to_utf8 ? 0 : (errno = EBADF, -1);
}

// 0 bytes if it is not CP932.
static int decode(const unsigned char* in, size_t left, uint32_t* code) {
    const unsigned char lead = in[0];
    if (lead < 0x80) {
        *code = lead;
        return 1;
    }
    if (lead >= 0xA1 && lead <= 0xDF) { // half-width katakana
        *code = 0xFF61 + (lead - 0xA1);
        return 1;
    }
    int row;
    if (lead >= 0x81 && lead <= 0x9F) {
        row = lead - 0x81;
    } else if (lead >= 0xE0 && lead <= 0xFC) {
        row = 31 + (lead - 0xE0);
    } else {
        return 0;
    }
    if (left < 2) {
        return -1; // incomplete
    }
    const unsigned char trail = in[1];
    if (trail < 0x40 || trail > 0xFC || CP932_DOUBLE[row][trail - 0x40] == 0) {
        return 0;
    }
    *code = CP932_DOUBLE[row][trail - 0x40];
    return 2;
}

size_t iconv(iconv_t cd, char** in, size_t* in_left, char** out, size_t* out_left) {
    if (cd != (iconv_t)&cp932_to_utf8) {
        errno = EBADF;
        return (size_t)-1;
    }
    if (in == NULL || *in == NULL) {
        return 0; // no shift state to reset
    }
    while (*in_left > 0) {
        uint32_t code = 0;
        const int used = decode((const unsigned char*)*in, *in_left, &code);
        if (used < 0) {
            errno = EINVAL;
            return (size_t)-1;
        }
        if (used == 0) {
            errno = EILSEQ;
            return (size_t)-1;
        }
        unsigned char bytes[3];
        size_t length;
        if (code < 0x80) {
            bytes[0] = (unsigned char)code;
            length = 1;
        } else if (code < 0x800) {
            bytes[0] = (unsigned char)(0xC0 | (code >> 6));
            bytes[1] = (unsigned char)(0x80 | (code & 0x3F));
            length = 2;
        } else {
            bytes[0] = (unsigned char)(0xE0 | (code >> 12));
            bytes[1] = (unsigned char)(0x80 | ((code >> 6) & 0x3F));
            bytes[2] = (unsigned char)(0x80 | (code & 0x3F));
            length = 3;
        }
        if (*out_left < length) {
            errno = E2BIG;
            return (size_t)-1;
        }
        memcpy(*out, bytes, length);
        *out += length;
        *out_left -= length;
        *in += used;
        *in_left -= (size_t)used;
    }
    return 0;
}
