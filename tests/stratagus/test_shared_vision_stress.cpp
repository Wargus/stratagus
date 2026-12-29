//       _________ __                 __
//      /   _____//  |_____________ _/  |______     ____  __ __  ______
//      \_____  /\   __ \_   _____/ \__   __/_____|  |  //  \____/ __ \
//      /        \  |  | /    |_   __|  | |  /  ___|  |  \   \  /  |  |
//     /_____  / /\\  / /___   / /_  |  | | |  \___ \  /|   /  /|  |  |
//           /_/  \_ \/____/\_\___/  |_| |_|/\___/ /_/ |___\_\ \|__|
//
// Stress tests for the fog-of-war / shared-vision machinery behind
// Wargus/wargus#539 (LAN desync correlated with shared vision).
//
// The tests below drive CommandSharedVision(), unit movement, deaths and
// sight-range changes on a bare map and verify that the per-player
// Visible[] reference counts round-trip exactly. CommandSharedVision()
// relies on this property: it unmarks the sight of every unit of a player
// and re-marks it, which must leave the tile reference counts unchanged.

#include <doctest.h>

#include <random>
#include <vector>

#include "actions.h"
#include "commands.h"
#include "fov.h"
#include "map.h"
#include "player.h"
#include "script.h"
#include "settings.h"
#include "stratagus.h"
#include "unit.h"
#include "unit_manager.h"
#include "unittype.h"
#include "util.h"

namespace
{

using VisibleSnapshot = std::vector<unsigned short>;

VisibleSnapshot SnapshotVisible(int player)
{
	VisibleSnapshot out;
	out.reserve(Map.Fields.size());
	for (const auto &mf : Map.Fields) {
		out.push_back(mf.playerInfo.Visible[player]);
	}
	return out;
}

std::vector<VisibleSnapshot> SnapshotAll()
{
	std::vector<VisibleSnapshot> out;
	for (int p = 0; p < PlayerMax; ++p) {
		out.push_back(SnapshotVisible(p));
	}
	return out;
}

/// The disable path of CommandSharedVision gives the opponent explored
/// terrain as a "good-bye" gift: tiles the opponent has not explored yet
/// become explored (Visible 0 -> 1) where the sharer has explored them.
/// Everything else must be untouched.
void CheckGoodbyeGiftRules(const VisibleSnapshot &beforeSharer, const VisibleSnapshot &beforeOpponent,
						   const VisibleSnapshot &afterSharer, const VisibleSnapshot &afterOpponent)
{
	REQUIRE(beforeSharer.size() == afterSharer.size());
	REQUIRE(beforeOpponent.size() == afterOpponent.size());
	for (size_t i = 0; i != beforeSharer.size(); ++i) {
		if (beforeOpponent[i] != afterOpponent[i]) {
			INFO("tile " << i << " opponent " << (int)beforeOpponent[i] << " -> " << (int)afterOpponent[i]
						 << ", sharer " << (int)beforeSharer[i] << " -> " << (int)afterSharer[i]);
			CHECK(beforeOpponent[i] == 0);
			CHECK(afterOpponent[i] == 1);
			CHECK(beforeSharer[i] >= 1);
		}
	}
}

struct FogStressEnv
{
	const int kMapWidth;
	const int kMapHeight;

	std::vector<std::unique_ptr<CUnit>> m_units;
	std::vector<std::unique_ptr<CUnitType>> m_types;
	std::vector<std::unique_ptr<CUnitStats>> m_stats;
	CUnitManager m_unitManager;

	FogStressEnv(int width = 24, int height = 24) : kMapWidth(width), kMapHeight(height)
	{
		CleanPlayers();
		Map.Info.MapWidth = kMapWidth;
		Map.Info.MapHeight = kMapHeight;
		Map.Create();
		Map.NoFogOfWar = false;
		for (int p = 0; p < PlayerMax; ++p) {
			Players[p].Index = p;
			Players[p].Type = p < 4 ? PlayerTypes::PlayerPerson : PlayerTypes::PlayerNobody;
		}
		NumPlayers = 4;
		ThisPlayer = &Players[0];
		UnitManager = &m_unitManager;
	}

	~FogStressEnv()
	{
		// Detach units from the map and players so global state stays clean
		// for the other test cases.
		for (auto &unit : m_units) {
			if (!unit->Removed) {
				Map.Remove(*unit);
			}
			unit->Removed = 1;
		}
		m_units.clear();
		m_types.clear();
		m_stats.clear();
		Map.Fields.clear();
		CleanPlayers();
		ThisPlayer = nullptr;
		UnitManager = nullptr;
	}

	CUnitType &MakeType(bool visibleUnderFog)
	{
		auto type = std::make_unique<CUnitType>();
		type->TileWidth = 1;
		type->TileHeight = 1;
		type->BoolFlag.resize(UnitTypeVar.GetNumberBoolFlag());
		type->BoolFlag[VISIBLEUNDERFOG_INDEX].value = visibleUnderFog ? 1 : 0;
		type->MapDefaultStat.Variables.resize(UnitTypeVar.GetNumberVariable());
		m_types.push_back(std::move(type));
		return *m_types.back();
	}

	CUnitStats &MakeStats()
	{
		auto stats = std::make_unique<CUnitStats>();
		stats->Variables.resize(UnitTypeVar.GetNumberVariable());
		m_stats.push_back(std::move(stats));
		return *m_stats.back();
	}

	CUnit &MakeUnit(CUnitType &type, CPlayer &player, Vec2i pos, int sight)
	{
		auto unit = std::make_unique<CUnit>();
		unit->Type = &type;
		unit->PlayerSlot = static_cast<size_t>(-1);
		unit->Refs = 1;
		unit->Removed = 0;
		unit->tilePos = pos;
		unit->Offset = Map.getIndex(pos);
		unit->CurrentSightRange = sight;
		unit->Variable.resize(UnitTypeVar.GetNumberVariable());
		unit->Stats = &MakeStats();
		unit->Orders.push_back(COrder::NewActionStill());
		player.AddUnit(*unit);
		m_units.push_back(std::move(unit));
		CUnit &ref = *m_units.back();
		Map.Insert(ref);
		MarkUnitFieldFlags(ref);
		MapMarkUnitSight(ref);
		UnitCountSeen(ref);
		return ref;
	}

	/// Mirrors CUnit::MoveToXY (the vision bookkeeping a moving unit performs).
	void MoveUnit(CUnit &unit, Vec2i to)
	{
		MapUnmarkUnitSight(unit);
		Map.Remove(unit);
		UnmarkUnitFieldFlags(unit);
		unit.tilePos = to;
		unit.Offset = Map.getIndex(to);
		Map.Insert(unit);
		MarkUnitFieldFlags(unit);
		UnitCountSeen(unit);
		MapMarkUnitSight(unit);
	}

	/// Approximates LetUnitDie for a unit without animation data: the unit
	/// leaves the map with its sight unmarked, gets the Die order and is put
	/// back as a "corpse" with zero sight range.
	void KillUnit(CUnit &unit)
	{
		unit.Remove(nullptr);
		unit.Destroyed = 1;
		unit.CurrentSightRange = 0;
		unit.Orders[0] = COrder::NewActionDie();
		unit.Removed = 0;
		Map.Insert(unit);
		// LetUnitDie marks sight here; with sight range 0 this is a no-op.
		MapMarkUnitSight(unit);
	}

	void ChangeSightRange(CUnit &unit, int range)
	{
		MapUnmarkUnitSight(unit);
		unit.CurrentSightRange = range;
		MapMarkUnitSight(unit);
	}
};

struct LuaUnitFixture
{
	LuaUnitFixture()
	{
		if (Lua) {
			lua_close(Lua);
			Lua = nullptr;
		}
		InitLua();
		UnitCclRegister();
	}

	~LuaUnitFixture()
	{
		if (Lua) {
			lua_close(Lua);
			Lua = nullptr;
		}
	}
};

/// CommandSharedVision unmarks and re-marks the sight of all units of the
/// player. For the player's own Visible[] this must be a perfect round trip;
/// the opponent's array is untouched on enable, and on disable may only gain
/// explored-by-gift tiles.
void RunToggleAndVerify(FogStressEnv & /*env*/, int player, int opponent, bool enable,
						const std::vector<VisibleSnapshot> &before)
{
	CommandSharedVision(player, enable, opponent);

	const auto after = SnapshotAll();
	INFO("CommandSharedVision(" << player << ", " << enable << ", " << opponent << ")");
	// The toggling player's own fog must round-trip.
	CHECK(before[player] == after[player]);
	if (enable) {
		// Enabling shared vision must not touch anybody else's fog.
		for (int p = 0; p < PlayerMax; ++p) {
			if (p != player) {
				CHECK(before[p] == after[p]);
			}
		}
	} else {
		CheckGoodbyeGiftRules(before[player], before[opponent], after[player], after[opponent]);
		for (int p = 0; p < PlayerMax; ++p) {
			if (p != player && p != opponent) {
				CHECK(before[p] == after[p]);
			}
		}
	}
}

/// The full unmark-all/mark-all round trip that CommandSharedVision relies on.
void CheckFullRoundTrip(CPlayer &player)
{
	const auto before = SnapshotVisible(player.Index);
	for (CUnit *unit : player.GetUnits()) {
		if (!unit->Destroyed) {
			MapUnmarkUnitSight(*unit);
		}
	}
	// After unmarking everything, every tile must be unexplored (0) or
	// explored-but-not-visible (1).
	for (size_t i = 0; i != before.size(); ++i) {
		INFO("tile " << i << " value " << (int)Map.Field(i)->playerInfo.Visible[player.Index]);
		CHECK(Map.Field(i)->playerInfo.Visible[player.Index] <= 1);
		if (before[i] >= 1) {
			CHECK(Map.Field(i)->playerInfo.Visible[player.Index] == 1);
		}
	}
	for (CUnit *unit : player.GetUnits()) {
		if (!unit->Destroyed) {
			MapMarkUnitSight(*unit);
		}
	}
	const auto after = SnapshotVisible(player.Index);
	for (size_t i = 0; i != before.size(); ++i) {
		INFO("tile " << i << " " << (int)before[i] << " -> " << (int)after[i]);
		CHECK(before[i] == after[i]);
	}
}

} // namespace

TEST_CASE("CommandSharedVision toggles preserve fog refcounts")
{
	FogStressEnv env;

	CUnitType &workerType = env.MakeType(false);
	CUnitType &buildingType = env.MakeType(true);

	CPlayer &p0 = Players[0];
	CPlayer &p1 = Players[1];
	CPlayer &p2 = Players[2];

	// Scattered workers with different sight ranges, plus one building that
	// is visible under fog.
	for (int i = 0; i < 6; ++i) {
		env.MakeUnit(workerType, p0, {3 + 3 * i, 4 + (i % 3)}, 2 + i % 3);
	}
	env.MakeUnit(buildingType, p0, {10, 10}, 3);
	for (int i = 0; i < 3; ++i) {
		env.MakeUnit(workerType, p1, {12 + 2 * i, 6 + i}, 3);
	}
	env.MakeUnit(workerType, p2, {20, 20}, 4);

	const auto before = SnapshotAll();

	// Enable twice in a row: the second call must be a no-op.
	RunToggleAndVerify(env, 0, 1, true, before);
	RunToggleAndVerify(env, 0, 1, true, SnapshotAll());

	RunToggleAndVerify(env, 0, 2, true, SnapshotAll());

	// Disable again; this time the opponents get the explored-tile gift.
	RunToggleAndVerify(env, 0, 1, false, SnapshotAll());
	RunToggleAndVerify(env, 0, 2, false, SnapshotAll());

	// Re-enable after disabling: shared vision must work repeatedly.
	RunToggleAndVerify(env, 0, 1, true, SnapshotAll());
	RunToggleAndVerify(env, 0, 2, true, SnapshotAll());

	for (int p = 0; p < 4; ++p) {
		CheckFullRoundTrip(Players[p]);
	}
}

TEST_CASE("CommandSharedVision with dying and dead units")
{
	FogStressEnv env;

	CUnitType &workerType = env.MakeType(false);
	CUnitType &buildingType = env.MakeType(true);

	CPlayer &p0 = Players[0];
	CPlayer &p1 = Players[1];

	CUnit &dying = env.MakeUnit(workerType, p0, {8, 8}, 3);
	CUnit &dead = env.MakeUnit(workerType, p0, {9, 8}, 3);
	CUnit &building = env.MakeUnit(buildingType, p1, {10, 9}, 2);
	env.MakeUnit(workerType, p0, {10, 8}, 4);

	// A unit in the Die action exercises the "_TileSeen" die hack during the
	// unmark phase of the shared-vision recount.
	dying.Orders[0] = COrder::NewActionDie();
	env.KillUnit(dead);

	auto before = SnapshotAll();
	RunToggleAndVerify(env, 0, 1, true, before);

	before = SnapshotAll();
	// The building's player toggles shared vision with player 0 while the
	// dead and dying units of player 0 lie under his own sight.
	RunToggleAndVerify(env, 1, 0, true, before);

	before = SnapshotAll();
	RunToggleAndVerify(env, 1, 0, false, before);

	CheckFullRoundTrip(Players[0]);
	CheckFullRoundTrip(Players[1]);
}

TEST_CASE("CommandSharedVision building reference bookkeeping")
{
	FogStressEnv env;

	CUnitType &workerType = env.MakeType(false);
	CUnitType &buildingType = env.MakeType(true);

	CPlayer &p0 = Players[0];
	CPlayer &p1 = Players[1];
	CPlayer &p2 = Players[2];

	CUnit &building = env.MakeUnit(buildingType, p0, {10, 10}, 2);
	CUnit &watcher = env.MakeUnit(workerType, p1, {10, 11}, 3);
	CUnit &farWatcher = env.MakeUnit(workerType, p2, {22, 22}, 2);

	// The watcher sees the building (first look: no refcount change), then
	// walks away (building goes under fog: refcount grows) and comes back
	// (building seen again: refcount drops). This is the Seen.ByPlayer /
	// Seen.Destroyed machinery that guards against releasing buildings too
	// early during the shared-vision recount.
	env.MoveUnit(watcher, {14, 11});
	env.MoveUnit(watcher, {10, 11});
	env.MoveUnit(farWatcher, {11, 22});
	env.MoveUnit(farWatcher, {22, 22});

	CHECK(building.Removed == 0);
	CHECK(building.Refs >= 1);

	auto before = SnapshotAll();
	RunToggleAndVerify(env, 1, 2, true, before);

	// Kill the building while both players watch it, then toggle again.
	env.KillUnit(building);

	before = SnapshotAll();
	RunToggleAndVerify(env, 1, 2, true, before);
	before = SnapshotAll();
	RunToggleAndVerify(env, 1, 2, false, before);

	// The destroyed building must not have been released by the recounts.
	CHECK(building.Removed == 0);
}

TEST_CASE("CommandSharedVision partner propagation")
{
	FogStressEnv env;

	CUnitType &workerType = env.MakeType(false);
	CUnitType &buildingType = env.MakeType(true);

	CPlayer &p0 = Players[0];
	CPlayer &p1 = Players[1];

	// Player 0's scout walks past player 1's building while the two players
	// share vision. This exercises the GetGaveVisionTo() partner propagation
	// in _TileSeen (UnitGoesUnder/OutOfFog for the partner), which only runs
	// when shared vision is set up.
	CUnit &building = env.MakeUnit(buildingType, p1, {10, 10}, 2);
	CUnit &scout = env.MakeUnit(workerType, p0, {6, 10}, 4);

	CommandSharedVision(0, true, 1);
	// Shared vision is one-way here: player 0 shares his vision with player 1.
	CHECK(Players[0].HasSharedVisionWith(Players[1]) == true);
	CHECK(Players[1].HasSharedVisionWith(Players[0]) == false);

	// Walk the scout onto and then past the building, with and without the
	// vision toggle in between.
	env.MoveUnit(scout, {10, 10});
	env.MoveUnit(scout, {14, 10});

	CHECK(building.Removed == 0);

	// Toggling shared vision off must leave the sharer's fog round-tripped
	// and only gift explored tiles to the partner.
	RunToggleAndVerify(env, 0, 1, false, SnapshotAll());

	// Re-enable and repeat the movement, then kill the building under the
	// scout's (shared) vision and toggle off and on again.
	RunToggleAndVerify(env, 0, 1, true, SnapshotAll());
	env.MoveUnit(scout, {10, 10});
	env.KillUnit(building);

	RunToggleAndVerify(env, 0, 1, false, SnapshotAll());
	RunToggleAndVerify(env, 0, 1, true, SnapshotAll());

	CHECK(building.Removed == 0);
	CheckFullRoundTrip(Players[0]);
	CheckFullRoundTrip(Players[1]);
}

TEST_CASE("UpdateUnitVariables tolerates a unit without orders")
{
	// Regression test for the heap-use-after-free found by the wargus#539
	// shared-vision stress: scripts (and missile damage) can call
	// UpdateUnitVariables on units whose orders were already cleared by
	// CUnit::Release, e.g. a depleted gold mine still referenced by a Lua
	// trigger. CurrentOrder() must not be dereferenced then.
	FogStressEnv env;

	CUnitType &type = env.MakeType(false);
	CUnit &unit = env.MakeUnit(type, Players[0], {5, 5}, 2);

	unit.Orders.clear();
	REQUIRE(unit.Orders.empty());

	// Before the fix this dereferenced a dangling order (heap-use-after-free
	// under AddressSanitizer).
	UpdateUnitVariables(unit);
	CHECK(unit.Variable[SHIELDPERMEABILITY_INDEX].Max == 100);
}

TEST_CASE("Lua rejects invalid and released unit mutations")
{
	FogStressEnv env;
	CUnitType &type = env.MakeType(false);
	for (auto &stats : type.Stats) {
		stats.Variables.resize(UnitTypeVar.GetNumberVariable());
	}
	CUnit *unit = MakeUnit(type, &Players[0]);
	REQUIRE(unit != nullptr);
	const int slot = UnitNumber(*unit);
	unit->Release();
	REQUIRE(unit->Released);
	REQUIRE(unit->Orders.empty());

	LuaUnitFixture lua;
	CHECK(luaL_dostring(Lua, "MoveUnit(999, {1, 1})") != 0);
	CHECK(luaL_dostring(Lua, "MoveUnit('3ff', {1, 1})") != 0);
	const std::string releasedMove = "MoveUnit(" + std::to_string(slot) + ", {1, 1})";
	CHECK(luaL_dostring(Lua, releasedMove.c_str()) != 0);
	CHECK(unit->Removed == 1);
	CHECK(unit->Destroyed == 1);

	// Read-only queries of a released unit remain valid.
	const std::string readReleased = "assert(GetUnitVariable(" + std::to_string(slot) + ", 'ResourcesHeld') == 0)";
	CHECK(luaL_dostring(Lua, readReleased.c_str()) == 0);
}

TEST_CASE("Shadow-casting FoV cache on a map taller than wide")
{
	// The shadow-caster's MarkedTilesCache is indexed as x + y * MapWidth.
	// When sized MapWidth * MapHeight it must also cover maps with
	// height > width; a Width*Width table is read in MarkTile and written
	// row-by-row in PrepareCache past its end for every sight refresh on
	// such maps (heap corruption, same class as Wargus/wargus#539).
	// Run sight refreshes over the whole map, incl. rows y >= width, and
	// let ASan judge.
	FogStressEnv env(12, 24);
	FieldOfView.Clean(); // force a resize for this map, independent of earlier tests
	const FieldOfViewTypes prevType = FieldOfView.GetType();
	FieldOfView.SetType(FieldOfViewTypes::cShadowCasting);

	CUnitType &workerType = env.MakeType(false);
	CUnitType &buildingType = env.MakeType(true);
	CUnit &scout = env.MakeUnit(workerType, Players[0], {5, 23}, 4);
	env.MakeUnit(buildingType, Players[1], {10, 20}, 3);

	// SetType performed a full-map re-mark; also walk the scout through
	// every row y >= kMapWidth (beyond the buggy cache size).
	for (int y = 23; y >= 12; --y) {
		env.MoveUnit(scout, {6, y});
	}
	env.MoveUnit(scout, {1, 12});

	const auto before = SnapshotAll();
	RunToggleAndVerify(env, 0, 1, true, before);

	FieldOfView.SetType(prevType);
}

TEST_CASE("Map recreation resets the shadow FoV cache")
{
	const FieldOfViewTypes prevType = FieldOfView.GetType();
	{
		FogStressEnv tallEnv(12, 24);
		FieldOfView.Clean();
		FieldOfView.SetType(FieldOfViewTypes::cShadowCasting);
		CUnitType &type = tallEnv.MakeType(false);
		tallEnv.MakeUnit(type, Players[0], {5, 23}, 4);
	}
	{
		// Do not clear the cache here. CMap::Create must invalidate the old
		// 12x24 table before this 24x24 map starts marking sight.
		FogStressEnv env;
		FieldOfView.SetType(FieldOfViewTypes::cShadowCasting);
		CUnitType &type = env.MakeType(false);
		env.MakeUnit(type, Players[0], {5, 23}, 4);
	}
	FieldOfView.SetType(prevType);
}

namespace
{

/// Shared (lockstep) simulation state, everything except the fields the
/// engine maintains per client on purpose: the SeenTile display memory,
/// minimap state and the unit.Seen.* ghost position/animation values.
struct SharedSimState {
	unsigned syncRandSeed = 0;
	unsigned syncHash = 0;
	std::vector<std::set<uint8_t>> gaveVision;
	std::vector<std::set<uint8_t>> sharedVision;
	std::vector<std::vector<unsigned int>> allied;
	std::vector<std::vector<unsigned int>> enemy;
	std::vector<int> refs;
	std::vector<std::vector<int>> visCount;
	std::vector<char> destroyed;
	std::vector<char> removed;
	std::vector<unsigned int> seenByPlayer;
	std::vector<unsigned int> seenDestroyed;
	std::vector<std::vector<unsigned short>> fieldVisible;
	std::vector<std::vector<unsigned char>> fieldVisCloak;

	bool operator==(const SharedSimState &o) const
	{
		return refs == o.refs && visCount == o.visCount && destroyed == o.destroyed
			   && removed == o.removed && seenByPlayer == o.seenByPlayer
			   && seenDestroyed == o.seenDestroyed && fieldVisible == o.fieldVisible
			   && fieldVisCloak == o.fieldVisCloak;
	}
};

SharedSimState SnapshotSharedState(FogStressEnv &env)
{
	SharedSimState s;
	s.syncRandSeed = SyncRandSeed;
	s.syncHash = SyncHash;
	for (int p = 0; p < PlayerMax; ++p) {
		s.gaveVision.push_back(Players[p].GetGaveVisionTo());
		s.sharedVision.push_back(Players[p].GetSharedVision());
		std::vector<unsigned int> alliedRow;
		std::vector<unsigned int> enemyRow;
		for (int q = 0; q < PlayerMax; ++q) {
			alliedRow.push_back(Players[p].IsAllied(q) ? 1u : 0u);
			enemyRow.push_back(Players[p].IsEnemy(q) ? 1u : 0u);
		}
		s.allied.push_back(std::move(alliedRow));
		s.enemy.push_back(std::move(enemyRow));
	}
	for (const auto &unit : env.m_units) {
		s.refs.push_back(unit->Refs);
		s.visCount.emplace_back(std::begin(unit->VisCount), std::end(unit->VisCount));
		s.destroyed.push_back(unit->Destroyed);
		s.removed.push_back(unit->Removed);
		s.seenByPlayer.push_back(unit->Seen.ByPlayer);
		s.seenDestroyed.push_back(unit->Seen.Destroyed);
	}
	for (int p = 0; p < PlayerMax; ++p) {
		std::vector<unsigned short> visible;
		std::vector<unsigned char> visCloak;
		for (const auto &mf : Map.Fields) {
			visible.push_back(mf.playerInfo.Visible[p]);
			visCloak.push_back(mf.playerInfo.VisCloak[p]);
		}
		s.fieldVisible.push_back(std::move(visible));
		s.fieldVisCloak.push_back(std::move(visCloak));
	}
	return s;
}

/// Builds an identical world and drives it with an identical sequence of
/// moves, deaths, shared-vision and diplomacy changes for every choice of
/// local player. A networked game runs exactly this on every machine with a
/// different ThisPlayer, so any divergence here is a client desync whose
/// command log stays byte-identical (Wargus/wargus#539 signature).
void BuildIdenticalWorldAndStress(FogStressEnv &env, int localPlayer, FieldOfViewTypes fovType)
{
	ThisPlayer = &Players[localPlayer];
	InitSyncRand();
	SyncHash = 0;
	FieldOfView.Clean();
	FieldOfView.SetType(fovType);

	CUnitType &workerType = env.MakeType(false);
	CUnitType &buildingType = env.MakeType(true);

	std::mt19937 rng(0xC0FFEEu);
	std::uniform_int_distribution<int> posDist(1, env.kMapWidth - 2);
	std::uniform_int_distribution<int> sightDist(1, 5);

	for (int p = 0; p < 4; ++p) {
		for (int i = 0; i < 4; ++i) {
			env.MakeUnit(workerType, Players[p], {posDist(rng), posDist(rng)}, sightDist(rng));
		}
		env.MakeUnit(buildingType, Players[p], {posDist(rng), posDist(rng)}, 3);
	}

	std::uniform_int_distribution<int> actionDist(0, 19);
	for (int step = 0; step != 500; ++step) {
		if (step == 250) {
			(void)SyncRand();
		}
		const int player = static_cast<int>(rng() % 4);
		CPlayer &p = Players[player];
		const int action = actionDist(rng);

		if (!p.GetUnits().empty()) {
			CUnit &unit = *p.GetUnits()[rng() % p.GetUnits().size()];
			switch (action) {
			case 0:
			case 1:
			case 2:
				env.MoveUnit(unit, {posDist(rng), posDist(rng)});
				break;
			case 3:
				if (!unit.Destroyed && unit.CurrentAction() != UnitAction::Die) {
					env.ChangeSightRange(unit, sightDist(rng));
				}
				break;
			case 4:
				if (!unit.Destroyed && unit.CurrentAction() != UnitAction::Die) {
					env.KillUnit(unit);
				}
				break;
			default:
				break;
			}
		}

		const int opponent = static_cast<int>(rng() % 4);
		if (action == 10 && opponent != player) {
			const bool currently = Players[player].HasSharedVisionWith(Players[opponent]);
			CommandSharedVision(player, !currently, opponent);
		} else if (action == 11 && opponent != player) {
			// Betrayal round trip: allied units become enemies mid-game, the
			// exact window in which stale allied selections could corrupt.
			CommandDiplomacy(player, EDiplomacy::Allied, opponent);
			CommandDiplomacy(opponent, EDiplomacy::Allied, player);
		} else if (action == 12 && opponent != player) {
			CommandDiplomacy(player, EDiplomacy::Enemy, opponent);
			CommandDiplomacy(opponent, EDiplomacy::Enemy, player);
		}
	}
}

} // namespace

TEST_CASE("Shared simulation state is independent of the local player")
{
	// Fog/vision bookkeeping must not read ThisPlayer: every network client
	// runs the same commands and has to end up with the same refs, VisCount,
	// Seen bits and tile counters. Rotate ThisPlayer across identical runs
	// and require the shared state to match, per Wargus/wargus#539.
	for (const auto fovType : {FieldOfViewTypes::cShadowCasting, FieldOfViewTypes::cSimpleRadial}) {
		CAPTURE(fovType);
		SharedSimState expected;
		for (int local = 0; local < 4; ++local) {
			CAPTURE(local);
			FogStressEnv env;
			BuildIdenticalWorldAndStress(env, local, fovType);
			const auto snap = SnapshotSharedState(env);
			if (local == 0) {
				expected = snap;
			} else {
				CHECK(snap.syncRandSeed == expected.syncRandSeed);
				CHECK(snap.syncHash == expected.syncHash);
				CHECK(snap.gaveVision == expected.gaveVision);
				CHECK(snap.sharedVision == expected.sharedVision);
				CHECK(snap.allied == expected.allied);
				CHECK(snap.enemy == expected.enemy);
				CHECK(snap.refs == expected.refs);
				CHECK(snap.visCount == expected.visCount);
				CHECK(snap.destroyed == expected.destroyed);
				CHECK(snap.removed == expected.removed);
				CHECK(snap.seenByPlayer == expected.seenByPlayer);
				CHECK(snap.seenDestroyed == expected.seenDestroyed);
				CHECK(snap.fieldVisible == expected.fieldVisible);
				CHECK(snap.fieldVisCloak == expected.fieldVisCloak);
			}
		}
	}
}

TEST_CASE("Randomized shared-vision and fog stress")
{
	for (const auto fovType : {FieldOfViewTypes::cShadowCasting, FieldOfViewTypes::cSimpleRadial}) {
		CAPTURE(fovType);
		FogStressEnv env;
		FieldOfView.SetType(fovType);

		CUnitType &workerType = env.MakeType(false);
		CUnitType &buildingType = env.MakeType(true);

		std::mt19937 rng(1234567u + static_cast<unsigned>(fovType));
		std::uniform_int_distribution<int> posDist(1, env.kMapWidth - 2);
		std::uniform_int_distribution<int> sightDist(1, 5);

		// Seed some units.
		for (int p = 0; p < 4; ++p) {
			for (int i = 0; i < 4; ++i) {
				env.MakeUnit(workerType, Players[p], {posDist(rng), posDist(rng)}, sightDist(rng));
			}
			env.MakeUnit(buildingType, Players[p], {posDist(rng), posDist(rng)}, 3);
		}

		std::uniform_int_distribution<int> actionDist(0, 99);
		for (int step = 0; step != 600; ++step) {
			const int action = actionDist(rng);
			const int player = static_cast<int>(rng() % 4);
			CPlayer &p = Players[player];

			if (!p.GetUnits().empty()) {
				CUnit &unit = *p.GetUnits()[rng() % p.GetUnits().size()];
				switch (action) {
				case 0:
				case 1:
				case 2:
					env.MoveUnit(unit, {posDist(rng), posDist(rng)});
					break;
				case 3:
					if (!unit.Destroyed && unit.CurrentAction() != UnitAction::Die) {
						env.ChangeSightRange(unit, sightDist(rng));
					}
					break;
				case 4:
					if (!unit.Destroyed && unit.CurrentAction() != UnitAction::Die) {
						env.KillUnit(unit);
					}
					break;
				default:
					break;
				}
			}

			if (action % 10 == 5) {
				// Random shared-vision toggle between two random players.
				const int opponent = static_cast<int>(rng() % 4);
				if (opponent != player) {
					const bool currently = Players[player].HasSharedVisionWith(Players[opponent]);
					const bool enable = rng() % 2 != 0;
					if (enable != currently) {
						const auto before = SnapshotAll();
						RunToggleAndVerify(env, player, opponent, enable, before);
					}
				}
			}

			if (action % 50 == 0) {
				// Periodically verify the full round trip for every player.
				for (int p = 0; p < 4; ++p) {
					CheckFullRoundTrip(Players[p]);
				}
			}
		}

		for (int p = 0; p < 4; ++p) {
			CheckFullRoundTrip(Players[p]);
		}
	}
}