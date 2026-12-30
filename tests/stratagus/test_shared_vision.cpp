//       _________ __                 __
//      /   _____//  |_____________ _/  |______     ____  __ __  ______
//      \_____  \\   __\_  __ \__  \\   __\__  \   / ___\|  |  \/  ___/
//      /        \\|  |  |  | \// __ \|  |  / __ \_/ /_/  >  |  /\___ |
//     /_______  /|__|  |__|  (____  /__| (____  /\___  /|____//____  >
//             \/                  \/          \//_____/            \/
//  ______________________                           ______________________
//                        T H E   W A R   B E G I N S
//         Stratagus - A free fantasy real time strategy game engine

#include <doctest.h>

#include "player.h"
#include "script.h"
#include "stratagus.h"

namespace
{
struct LuaPlayerFixture
{
	LuaPlayerFixture()
	{
		CleanPlayers();
		InitLua();
		PlayerCclRegister();
	}

	~LuaPlayerFixture()
	{
		if (Lua) {
			lua_close(Lua);
			Lua = nullptr;
		}
		CleanPlayers();
	}
};
} // namespace

TEST_CASE("Player load preserves mutual shared vision")
{
	LuaPlayerFixture fixture;
	REQUIRE(Lua != nullptr);

	const char *script = R"(
Player(0, "shared-vision", "____X___________")
Player(4, "shared-vision", "X_______________")
)";
	REQUIRE(luaL_dostring(Lua, script) == 0);

	CHECK(Players[0].HasSharedVisionWith(Players[4]));
	CHECK(Players[4].HasSharedVisionWith(Players[0]));
	CHECK(Players[0].GetSharedVision().count(4) == 1);
	CHECK(Players[4].GetSharedVision().count(0) == 1);
}
