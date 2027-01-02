// deps.cmake gives lobject.c this function for snprintf, which is slow for the many small whole numbers scripts turn
// into text.
#include <lua.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

int yataidon_3ds_lua_snprintf(char* to, size_t size, const char* format, ...);

int yataidon_3ds_lua_snprintf(char* to, size_t size, const char* format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int length;
    char digits[20]; // 19 and a sign
    // lobject.c knows three formats: a whole number's, "%.14g" and "%p".
    if (strcmp(format, LUA_INTEGER_FMT) == 0 && size > sizeof digits) {
        const lua_Integer value = va_arg(arguments, lua_Integer);
        lua_Unsigned rest = value < 0 ? 0 - (lua_Unsigned)value : (lua_Unsigned)value;
        char* first = digits + sizeof digits;
        while (rest > UINT32_MAX) {
            *--first = (char)('0' + rest % 10);
            rest /= 10;
        }
        uint32_t small = (uint32_t)rest;
        do {
            *--first = (char)('0' + small % 10);
            small /= 10;
        } while (small != 0);
        if (value < 0) {
            *--first = '-';
        }
        length = (int)(digits + sizeof digits - first);
        memcpy(to, first, (size_t)length);
        to[length] = '\0';
    } else {
        length = vsnprintf(to, size, format, arguments);
    }
    va_end(arguments);
    return length;
}
