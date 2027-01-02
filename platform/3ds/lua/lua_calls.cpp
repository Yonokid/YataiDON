// Linked with --wrap=luaT_callTMres. The scripts' frequent small calls go through Lua's own structures: names are
// compared by address (Lua keeps every short string once). Anything else takes the general way before anything has
// happened, so results and errors are the same. What is remembered lives in the Lua state and ends with it.
#include "lua_calls.h"

#include <climits> // before lua.h: luaconf.h looks for LLONG_MAX, which only this header is sure to define
#include <cmath>
#include <cstddef>
#include <iterator>
#include <new>
#include <span>

#include "libs/file/script.h"
#include "objects/song_select/file_navigator/box_back.h"
#include "objects/song_select/file_navigator/box_dan.h"
#include "objects/song_select/file_navigator/box_folder.h"
#include "objects/song_select/file_navigator/box_song.h"
#include "platform/platform.h"

#define Value LuaValue // Lua's name for its union, which rapidjson uses as well
extern "C" {
#include <lapi.h>
#include <lauxlib.h>
#include <lgc.h>
#include <lmem.h>
#include <lobject.h>
#include <lstate.h>
#include <lstring.h>
#include <ltable.h>

void __real_luaT_callTMres(lua_State* L, const TValue* f, const TValue* p1, const TValue* p2, StkId res);
void __wrap_luaT_callTMres(lua_State* L, const TValue* f, const TValue* p1, const TValue* p2, StkId res);
}

static_assert(LUA_VERSION_RELEASE_NUM == 50408,
              "lua_calls.cpp reads Lua's tables itself: check it against this release");

namespace {

    struct StackTop {
        lua_State* L;
        int top;
        explicit StackTop(lua_State* L) : L(L), top(lua_gettop(L)) {}
        ~StackTop() { lua_settop(L, top); }
        StackTop(const StackTop&) = delete;
        StackTop& operator=(const StackTop&) = delete;
    };

    const TValue* upvalue(const lua_State* L, int i) {
        return &clCvalue(s2v(L->ci->func.p))->upvalue[i - 1];
    }

    enum Name {
        X,
        Y,
        FADE,
        FRAME,
        INDEX,
        X2,
        Y2,
        SCALE,
        CENTER,
        MIRROR,
        COLOR,
        ROTATION,
        ORIGIN,
        BLEND,
        SRC,
        PARAMETERS,
        WIDTH = PARAMETERS,
        HEIGHT,
        ADDITIVE,
        NAMES
    };
    constexpr const char* NAME_TEXTS[] = {"x",      "y",     "fade",   "frame",  "index",  "x2",
                                          "y2",     "scale", "center", "mirror", "color",  "rotation",
                                          "origin", "blend", "src",    "width",  "height", "additive"};
    static_assert(std::size(NAME_TEXTS) == NAMES);

    // A userdata in the registry; its user value is a table that keeps the strings.
    struct Known {
        const Table* texture_meta;
        const TString* names[NAMES];
    };
    const char known_key = 0;

    // The value as lua_number_or in script.cpp reads it: anything but a number leaves `out` alone.
    template<typename T>
    void read_number(const TValue* value, T& out) {
        if (ttisfloat(value)) {
            if constexpr (std::is_integral_v<T>) {
                out = static_cast<T>(llround(fltvalue(value)));
            } else {
                out = static_cast<T>(fltvalue(value));
            }
        } else if (ttisinteger(value)) {
            if constexpr (std::is_integral_v<T>) {
                out = static_cast<T>(ivalue(value));
            } else {
                out = static_cast<T>(static_cast<lua_Number>(ivalue(value)));
            }
        }
    }

    bool has_fields(const TValue* value) {
        return ttistable(value) || ttisfulluserdata(value);
    }

    bool is_plain_table(const TValue* value) {
        return ttistable(value) && hvalue(value)->metatable == nullptr;
    }

    bool read_parameter(const Known& known, Name name, const TValue* value, DrawTextureParams& params) {
        switch (name) {
        case X:
            read_number(value, params.x);
            break;
        case Y:
            read_number(value, params.y);
            break;
        case FADE:
            read_number(value, params.fade);
            break;
        case FRAME:
            read_number(value, params.frame);
            break;
        case INDEX:
            read_number(value, params.index);
            break;
        case X2:
            read_number(value, params.x2);
            break;
        case Y2:
            read_number(value, params.y2);
            break;
        case SCALE:
            read_number(value, params.scale);
            break;
        case ROTATION:
            read_number(value, params.rotation);
            break;
        case CENTER:
            if (ttisboolean(value)) {
                params.center = ttistrue(value);
            }
            break;
        case MIRROR:
            if (ttisstring(value)) {
                params.mirror = mirror_from_string(getstr(tsvalue(value)));
            }
            break;
        case BLEND:
            if (ttisshrstring(value) && tsvalue(value) == known.names[ADDITIVE]) {
                params.blend = blend_mode::ADDITIVE;
            }
            break;
        case COLOR:
            if (has_fields(value)) {
                if (!is_plain_table(value)) {
                    return false;
                }
                Table* const color = hvalue(value);
                read_number(luaH_getint(color, 1), params.color.r);
                read_number(luaH_getint(color, 2), params.color.g);
                read_number(luaH_getint(color, 3), params.color.b);
                read_number(luaH_getint(color, 4), params.color.a);
            }
            break;
        case ORIGIN:
            if (has_fields(value)) {
                if (!is_plain_table(value)) {
                    return false;
                }
                read_number(luaH_getint(hvalue(value), 1), params.origin.x);
                read_number(luaH_getint(hvalue(value), 2), params.origin.y);
            }
            break;
        case SRC:
            if (has_fields(value)) {
                if (!is_plain_table(value)) {
                    return false;
                }
                Table* const from = hvalue(value);
                const auto field = [&](Name key) {
                    return luaH_getshortstr(from, const_cast<TString*>(known.names[key]));
                };
                Rect rect{0.0f, 0.0f, 0.0f, 0.0f};
                read_number(field(X), rect.x);
                read_number(field(Y), rect.y);
                read_number(field(WIDTH), rect.width);
                read_number(field(HEIGHT), rect.height);
                params.src = rect;
            }
            break;
        default:
            break;
        }
        return true;
    }

    // What parse_draw_params in script.cpp reads, into fresh `params`. False: a value it has to read itself.
    bool read_parameters(const Known& known, const TValue* value, DrawTextureParams& params) {
        if (!is_plain_table(value)) {
            return ttisnil(value);
        }
        const Table* const table = hvalue(value);
        const Node* node = gnode(table, 0);
        for (const Node* const end = node + sizenode(table); node != end; node++) {
            if (isempty(gval(node)) || !keyisshrstr(node)) {
                continue;
            }
            const TString* const key = keystrval(node);
            int name = 0;
            while (name < PARAMETERS && known.names[name] != key) {
                name++;
            }
            if (!read_parameter(known, static_cast<Name>(name), gval(node), params)) {
                return false;
            }
        }
        return true;
    }

    [[gnu::noinline]] int draw_texture_general(lua_State* L) {
        lua_pushvalue(L, lua_upvalueindex(1));
        lua_insert(L, 1);
        lua_call(L, lua_gettop(L) - 1, 0);
        return 0;
    }

    // sol2 makes the metatable of a shared texture when it pushes the first one, so it is learnt from a drawing.
    [[gnu::noinline]] bool is_first_texture(lua_State* L, Known& known, const Table* meta) {
        if (known.texture_meta != nullptr) {
            return false;
        }
        const StackTop guard(L);
        luaL_getmetatable(L, sol::usertype_traits<sol::d::u<TextureObject>>::metatable().c_str());
        if (!lua_istable(L, -1) || lua_topointer(L, -1) != meta) {
            return false;
        }
        known.texture_meta = meta;
        return true;
    }

    int draw_texture(lua_State* L) {
        const auto argument = [L](int i) { return s2v(L->ci->func.p + i); };
        const std::ptrdiff_t count = L->top.p - (L->ci->func.p + 1);
        if (count >= 1 && ttisfulluserdata(argument(1))) {
            Known& known = *reinterpret_cast<Known*>(getudatamem(uvalue(upvalue(L, 2))));
            const Udata* const handle = uvalue(argument(1));
            const Table* const meta = handle->metatable;
            if (meta != nullptr && (meta == known.texture_meta || is_first_texture(L, known, meta))) {
                // sol2 puts the object's address in front of the shared pointer.
                TextureObject* const texture = *reinterpret_cast<TextureObject* const*>(getudatamem(handle));
                DrawTextureParams params;
                if (texture != nullptr && (count < 2 || read_parameters(known, argument(2), params))) {
                    script_manager.tex.draw_texture(texture, params);
                    return 0;
                }
            }
        }
        return draw_texture_general(L);
    }

    // cached_method_index in script.cpp, the __index of every type the game binds: it answers methods out of a table.
    // Its closure holds that table and sol2's own __index.
    lua_CFunction method_index = nullptr;

    bool is_method_index(const TValue* function) {
        return ttisCclosure(function) && clCvalue(function)->f == method_index && method_index != nullptr;
    }

    const char bases_key = 0;

    // Notes in the table on top of the stack where sol2 goes on looking for a name one of these types does not have
    // itself. A type that is missing here is only slower.
    template<typename Base, typename... Derived>
    void note_base(lua_State* L) {
        static_assert((std::is_base_of_v<Base, Derived> && ...));
        const StackTop guard(L);
        const int table = guard.top;
        const auto storage_of = [L]<typename Type>(std::type_identity<Type>) -> const void* {
            const auto storage = sol::u_detail::maybe_get_usertype_storage<Type>(L);
            return storage ? static_cast<const sol::u_detail::usertype_storage_base*>(&*storage) : nullptr;
        };
        const void* const base = storage_of(std::type_identity<Base>{});
        for (const void* const derived : {storage_of(std::type_identity<Derived>{})...}) {
            if (base != nullptr && derived != nullptr) {
                lua_pushlightuserdata(L, const_cast<void*>(base));
                lua_rawsetp(L, table, derived);
            }
        }
    }

    const sol::u_detail::index_call_storage* find_entry(lua_State* L, int index, std::string_view name) {
        const StackTop guard(L);
        // Five upvalues, the last one sol2's mark: the __index of a type (usertype_storage_base::change_indexing).
        constexpr int MARK = 5;
        if (lua_getupvalue(L, index, MARK + 1) != nullptr || lua_getupvalue(L, index, MARK) == nullptr ||
            !lua_isinteger(L, -1) || lua_tointeger(L, -1) != sol::u_detail::toplevel_magic ||
            lua_getupvalue(L, index, sol::u_detail::usertype_storage_index) == nullptr) {
            return nullptr;
        }
        const void* storage = lua_touserdata(L, -1);
        lua_rawgetp(L, LUA_REGISTRYINDEX, &bases_key);
        while (storage != nullptr) {
            const auto& keys = static_cast<const sol::u_detail::usertype_storage_base*>(storage)->string_keys;
            if (const auto entry = keys.find(name); entry != keys.end()) {
                return &entry->second;
            }
            lua_rawgetp(L, -1, storage);
            storage = lua_touserdata(L, -1);
            lua_pop(L, 1);
        }
        return nullptr;
    }

    int read_field(lua_State* L) {
        const auto* const entry = static_cast<const sol::u_detail::index_call_storage*>(pvalue(upvalue(L, 1)));
        return entry->index(L, entry->binding_data);
    }

    // A field's entry goes into a table of its own, which the table of methods has for a metatable: that one is only
    // read directly, so it is in nobody's way.
    int first_index(lua_State* L) {
        constexpr int OBJECT = 1, NAME = 2, INDEX_FUNCTION = 3, METHODS = 4, SOL_INDEX = 5, RESULT = 6;
        lua_settop(L, NAME);
        if (luaL_getmetafield(L, OBJECT, "__index") != LUA_TFUNCTION) {
            return luaL_error(L, "no __index"); // cannot be: Lua has just called it
        }
        lua_getupvalue(L, INDEX_FUNCTION, 1);
        lua_getupvalue(L, INDEX_FUNCTION, 2);
        lua_pushvalue(L, SOL_INDEX);
        lua_pushvalue(L, OBJECT);
        lua_pushvalue(L, NAME);
        lua_call(L, 2, 1);
        size_t length = 0;
        const char* const name = lua_tolstring(L, NAME, &length);
        if (lua_type(L, RESULT) == LUA_TFUNCTION) {
            lua_pushvalue(L, NAME);
            lua_pushvalue(L, RESULT);
            lua_rawset(L, METHODS);
        } else if (const auto* const entry = find_entry(L, SOL_INDEX, {name, length})) {
            if (lua_getmetatable(L, METHODS) == 0) {
                lua_newtable(L);
                lua_pushvalue(L, -1);
                lua_setmetatable(L, METHODS);
            }
            lua_pushvalue(L, NAME);
            lua_pushlightuserdata(L, const_cast<sol::u_detail::index_call_storage*>(entry));
            lua_pushcclosure(L, sol::detail::static_trampoline<read_field>, 1);
            lua_rawset(L, -3);
        }
        lua_settop(L, RESULT);
        return 1;
    }

    // A table with the same names, each with its field's place in `fields` for a value, kept in the registry under
    // `kind`.
    void make_record_shape(lua_State* L, const void* kind, std::span<const LuaField> fields) {
        lua_createtable(L, 0, static_cast<int>(fields.size()));
        for (size_t i = 0; i < fields.size(); i++) {
            lua_pushinteger(L, static_cast<lua_Integer>(i));
            lua_setfield(L, -2, fields[i].name);
        }
        lua_pushvalue(L, -1);
        lua_rawsetp(L, LUA_REGISTRYINDEX, kind);
    }

} // namespace

extern "C" void __wrap_luaT_callTMres(lua_State* L, const TValue* f, const TValue* p1, const TValue* p2, StkId res) {
    if (is_method_index(f) && ttisshrstring(p2)) {
        Table* const methods = hvalue(&clCvalue(f)->upvalue[0]);
        const TValue* const method = luaH_getshortstr(methods, tsvalue(p2));
        if (!isempty(method)) {
            setobj2s(L, res, method);
            return;
        }
        if (methods->metatable != nullptr) {
            const TValue* const field = luaH_getshortstr(methods->metatable, tsvalue(p2));
            if (!isempty(field)) {
                __real_luaT_callTMres(L, field, p1, p2, res);
                return;
            }
        }
        TValue first;
        setfvalue(&first, first_index);
        __real_luaT_callTMres(L, &first, p1, p2, res);
        return;
    }
    __real_luaT_callTMres(L, f, p1, p2, res);
}

bool platform_read_draw_params(lua_State* L, int index, DrawTextureParams& params) {
    lua_rawgetp(L, LUA_REGISTRYINDEX, &known_key);
    const auto* const known = static_cast<const Known*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    DrawTextureParams read;
    if (known == nullptr || !read_parameters(*known, s2v(L->ci->func.p + index), read)) {
        return false;
    }
    params = read;
    return true;
}

// A copy of the shape's nodes with the values put in: the same table, down to the order pairs() goes in, as from
// setting one field after the other.
bool platform_push_lua_record(lua_State* L, const void* kind, std::span<const LuaField> fields) {
    if (lua_rawgetp(L, LUA_REGISTRYINDEX, kind) != LUA_TTABLE) {
        lua_pop(L, 1);
        make_record_shape(L, kind, fields);
    }
    const Table* const shape = hvalue(s2v(L->top.p - 1));
    Table* const table = luaH_new(L);
    sethvalue2s(L, L->top.p - 1, table); // in the shape's place, which the registry keeps
    table->node = luaM_newvector(L, sizenode(shape), Node);
    table->lsizenode = shape->lsizenode;
    table->lastfree = table->node + (shape->lastfree - shape->node);
    for (int i = 0; i < sizenode(shape); i++) {
        Node* const node = gnode(table, i);
        *node = *gnode(shape, i);
        if (isempty(gval(node))) {
            continue;
        }
        const LuaField& field = fields[static_cast<size_t>(ivalue(gval(node)))];
        switch (field.type) {
        case LuaField::Type::BOOLEAN:
            if (field.boolean) {
                setbtvalue(gval(node));
            } else {
                setbfvalue(gval(node));
            }
            break;
        case LuaField::Type::INTEGER:
            setivalue(gval(node), field.integer);
            break;
        case LuaField::Type::NUMBER:
            setfltvalue(gval(node), field.number);
            break;
        }
    }
    luaC_checkGC(L);
    return true;
}

void lua_calls::bindings_ready(lua_State* L) {
    const StackTop guard(L);
    auto* const known = new (lua_newuserdatauv(L, sizeof(Known), 1)) Known{};
    const int known_index = lua_gettop(L);
    lua_createtable(L, NAMES, 0);
    for (int i = 0; i < NAMES; i++) {
        lua_pushstring(L, NAME_TEXTS[i]);
        known->names[i] = tsvalue(s2v(L->top.p - 1));
        lua_rawseti(L, -2, i + 1);
    }
    lua_setiuservalue(L, known_index, 1);
    lua_pushvalue(L, known_index);
    lua_rawsetp(L, LUA_REGISTRYINDEX, &known_key);

    if (lua_getglobal(L, "tex") == LUA_TTABLE && lua_getfield(L, -1, "draw_texture") == LUA_TFUNCTION) {
        lua_pushvalue(L, known_index);
        lua_pushcclosure(L, sol::detail::static_trampoline<draw_texture>, 2);
        lua_setfield(L, -2, "draw_texture");
    }

    lua_newtable(L);
    note_base<BaseAnimation, FadeAnimation, MoveAnimation, TextureChangeAnimation, TextStretchAnimation,
              TextureResizeAnimation>(L);
    note_base<BaseBox, SongBox, FolderBox, BackBox, DanBox>(L);
    lua_rawsetp(L, LUA_REGISTRYINDEX, &bases_key);

    // cached_method_index is known by its closure: a table and sol2's function.
    method_index = nullptr;
    luaL_getmetatable(L, sol::usertype_traits<BaseBox*>::metatable().c_str());
    if (lua_istable(L, -1) && lua_getfield(L, -1, "__index") == LUA_TFUNCTION) {
        const TValue* const index = s2v(L->top.p - 1);
        if (ttisCclosure(index) && clCvalue(index)->nupvalues == 2 && ttistable(&clCvalue(index)->upvalue[0]) &&
            ttisCclosure(&clCvalue(index)->upvalue[1])) {
            method_index = clCvalue(index)->f;
        }
    }
}
