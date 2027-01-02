// Linked with --wrap=luaL_loadfilex. Lua's own loader reads 1 KB at a time, and every read is a request to the file
// system.
#include <fcntl.h>
#include <lauxlib.h>
#include <lua.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int __real_luaL_loadfilex(lua_State* state, const char* name, const char* mode);
int __wrap_luaL_loadfilex(lua_State* state, const char* name, const char* mode);

static char* read_whole(const char* name, size_t* size) {
    const int file = open(name, O_RDONLY);
    if (file < 0) {
        return NULL;
    }
    struct stat info;
    char* text = NULL;
    if (fstat(file, &info) == 0 && S_ISREG(info.st_mode) && info.st_size > 0) {
        text = malloc((size_t)info.st_size);
    }
    size_t have = 0;
    while (text != NULL && have < (size_t)info.st_size) {
        const ssize_t got = read(file, text + have, (size_t)info.st_size - have);
        if (got <= 0) {
            free(text);
            text = NULL;
            break;
        }
        have += (size_t)got;
    }
    close(file);
    *size = have;
    return text;
}

int __wrap_luaL_loadfilex(lua_State* state, const char* name, const char* mode) {
    size_t size = 0;
    char* const text = name != NULL ? read_whole(name, &size) : NULL;
    if (text == NULL) {
        return __real_luaL_loadfilex(state, name, mode); // and it words the error
    }
    // As Lua does: a byte order mark is skipped, and a first line starting with '#' (its line end stays, for the line
    // numbers).
    const char* from = text;
    if (size >= 3 && memcmp(from, "\xEF\xBB\xBF", 3) == 0) {
        from += 3;
        size -= 3;
    }
    if (size > 0 && *from == '#') {
        const char* const end = memchr(from, '\n', size);
        size = end != NULL ? size - (size_t)(end - from) : 0;
        from = end != NULL ? end : from;
        if (size > 1 && from[1] == LUA_SIGNATURE[0]) { // a compiled script
            ++from;
            --size;
        }
    }
    const char* const chunk = lua_pushfstring(state, "@%s", name);
    const int status = luaL_loadbufferx(state, from, size, chunk, mode);
    lua_remove(state, -2);
    free(text);
    return status;
}
