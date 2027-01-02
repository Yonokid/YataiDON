#pragma once

struct lua_State;

namespace lua_calls {

    // The game has registered everything its scripts can call in this state.
    void bindings_ready(lua_State* state);

} // namespace lua_calls
