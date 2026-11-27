#include <Geode/Geode.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <unordered_set>
#include <chrono>
#include <cmath>
#include "Common.hpp"
#include "Obstacles.hpp"

using namespace geode::prelude;
using namespace gdp;
using Clock = std::chrono::steady_clock;

static Macro s_macro; // macro currently being played back

// =============================================================================
//  Hooks
// =============================================================================

class $modify(GDPPlayLayer, PlayLayer) {
	void update(float dt) {
		// While searching/verifying, only our own stepper may advance the game.
		if ((g.mode == Mode::Search || g.mode == Mode::Verify) && !g.stepping) return;
		PlayLayer::update(dt);
	}

	void destroyPlayer(PlayerObject* p, GameObject* o) {
		if (g.mode == Mode::Search || g.mode == Mode::Verify) { g.died = true; return; } // no death FX, no reset
		PlayLayer::destroyPlayer(p, o);
	}

	void levelComplete() {
		if (g.mode == Mode::Search || g.mode == Mode::Verify) { g.completed = true; return; }
		if (g.mode == Mode::Play) g.mode = Mode::Idle;
		PlayLayer::levelComplete();
	}

	void resetLevel() {
		PlayLayer::resetLevel();
		if (g.mode == Mode::Play) { g.stepsRun = 0; g.cursor = 0; }
	}

	void onQuit() {
		g.mode = Mode::Idle;
		PlayLayer::onQuit();
	}
};

// One input-injection point shared by search, verify and playback, so all three
// see the exact same timing.
class $modify(GDPBaseLayer, GJBaseGameLayer) {
	void processCommands(float dt, bool isHalfTick, bool isLastTick) {
		// Count/inject only on full ticks so one physics step == one stepsRun.
		if (!isHalfTick && g.mode != Mode::Idle && static_cast<GJBaseGameLayer*>(PlayLayer::get()) == this) {
			if (g.mode == Mode::Search) {
				if (g.pending >= 0) {
					this->handleButton(g.pending == 1, 1, true);
					g.pending = -1;
				}
			}
			else if (g.events) {
				auto const& ev = *g.events;
				while (g.cursor < ev.size() && ev[g.cursor].frame <= g.stepsRun) {
					this->handleButton(ev[g.cursor].down, 1, true);
					++g.cursor;
				}
			}
			++g.stepsRun;
		}
		GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
	}
};

// =============================================================================
//  Searcher: obstacle scan -> backtracking search -> replay verification -> save
// =============================================================================

namespace {
	constexpr int kMaxFrames = 240 * 60 * 15; // give up after 15 in-game minutes

	uint64_t mix(uint64_t h, uint64_t v) {
		return h ^ (v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2));
	}
	uint64_t q(double v) { return (uint64_t)(int64_t)std::llround(v * 1000.0); }

	// ---- game-binding adapter: if a binding differs in your Geode build, fix it HERE ----
	CheckpointObject* simSave(PlayLayer* pl) {
		auto cp = pl->createCheckpoint();
		cp->retain();
		if (pl->m_checkpointArray) pl->m_checkpointArray->removeAllObjects(); // we own our checkpoints
		return cp;
	}
	void simRestore(PlayLayer* pl, CheckpointObject* cp) {
		pl->loadFromCheckpoint(cp);
		g.died = false;
		g.completed = false;
		g.pending = -1;
	}
	// Advance exactly one physics step (counted in processCommands).
	// For more speed you can try pl->GJBaseGameLayer::update(dt) here instead.
	void simStep(PlayLayer* pl, float dt) {
		g.stepping = true;
		int before = g.stepsRun;
		for (int i = 0; i < 4 && g.stepsRun == before; ++i) pl->update(dt);
		g.stepping = false;
	}
}

class Searcher : public CCNode {
	enum class Phase { Init, Search, Verify };
	struct Node {
		CheckpointObject* cp;
		int frame;
		bool held;
		int tried;       // actions tried here: 1 = "keep input", 2 = also "toggle input"
		uint64_t key;    // state hash, for the dead-state memo
		size_t evCount;  // m_events.size() at this node
	};

	Phase m_phase = Phase::Init;
	bool m_running = true;
	ObstacleMap m_obst;
	std::vector<Node> m_stack;
	std::unordered_set<uint64_t> m_dead;
	std::vector<PathEvent> m_events;
	bool m_held = false;
	float m_dt = 1.f / 240.f;
	float m_lookahead = 220.f;
	int m_step = 1;
	size_t m_maxCp = 2500;
	double m_limit = 600;
	int m_budget = 10;
	int64_t m_levelId = 0;
	float m_x0 = 0.f;
	size_t m_backtracks = 0;
	size_t m_maxDepth = 0;
	float m_bestPct = 0.f;
	CCLabelBMFont* m_label = nullptr;
	Clock::time_point m_t0 = Clock::now();

public:
	static void start(PlayLayer*) {
		auto s = new Searcher();
		if (s && s->init()) { s->autorelease(); CCScene::get()->addChild(s, 9999); }
		else CC_SAFE_DELETE(s);
	}

	~Searcher() {
		freeStack();
		if (g.mode == Mode::Search || g.mode == Mode::Verify) g.mode = Mode::Idle;
	}

private:
	bool init() override {
		if (!CCNode::init()) return false;
		auto mod = Mod::get();
		m_lookahead = (float)mod->getSettingValue<double>("lookahead");
		m_step = (int)mod->getSettingValue<int64_t>("decision-step");
		m_maxCp = (size_t)mod->getSettingValue<int64_t>("max-checkpoints");
		m_limit = (double)mod->getSettingValue<int64_t>("time-limit");
		m_budget = (int)mod->getSettingValue<int64_t>("budget-ms");

		m_label = CCLabelBMFont::create("Pathfinder: starting...", "bigFont.fnt");
		m_label->setScale(0.45f);
		m_label->setAnchorPoint({0.f, 1.f});
		auto win = CCDirector::get()->getWinSize();
		m_label->setPosition({8.f, win.height - 6.f});
		this->addChild(m_label);
		this->scheduleUpdate();
		return true;
	}

	void freeStack() {
		for (auto& n : m_stack) n.cp->release();
		m_stack.clear();
	}

	void finish(std::string const& msg, bool ok) {
		if (!m_running) return;
		m_running = false;
		log::info("[pathfinder] {}", msg);
		Notification::create(msg, ok ? NotificationIcon::Success : NotificationIcon::Error, 4.f)->show();
		freeStack();
		g.mode = Mode::Idle;
		g.events = nullptr;
		if (auto pl = PlayLayer::get()) pl->resetLevelFromStart();
		this->retain();
		this->unscheduleUpdate();
		this->removeFromParentAndCleanup(true);
		this->autorelease();
	}

	void resetRun(PlayLayer* pl) {
		pl->resetLevelFromStart();
		g.stepsRun = 0;
		g.cursor = 0;
		g.pending = -1;
		g.died = false;
		g.completed = false;
		g.events = &m_events;
		m_held = false;
	}

	uint64_t stateKey(PlayLayer* pl, int f, bool held) {
		auto p = pl->m_player1;
		uint64_t h = 1469598103934665603ULL;
		h = mix(h, (uint64_t)f);
		h = mix(h, q(p->getPositionX()));
		h = mix(h, q(p->getPositionY()));
		h = mix(h, q(p->m_yVelocity));
		h = mix(h, (uint64_t)p->m_isUpsideDown);
		h = mix(h, (uint64_t)p->m_isOnGround);
		h = mix(h, (uint64_t)held);
		return h;
	}

	// ------------------------------------------------------------------ update
	void update(float) override {
		if (!m_running) return;
		auto pl = PlayLayer::get();
		if (!pl || !pl->m_player1) return finish("Pathfinder: level closed", false);
		if (std::chrono::duration<double>(Clock::now() - m_t0).count() > m_limit)
			return finish("Pathfinder: time limit reached, no path found", false);

		if (m_phase == Phase::Init) return initRun(pl);

		auto deadline = Clock::now() + std::chrono::milliseconds(m_budget);
		while (m_running && Clock::now() < deadline) {
			if (m_phase == Phase::Search) searchUnit(pl);
			else verifyUnit(pl);
		}
		if (m_running) updateLabel(pl);
	}

	void updateLabel(PlayLayer* pl) {
		double secs = std::chrono::duration<double>(Clock::now() - m_t0).count();
		m_label->setString(fmt::format("{}  {:.1f}%  depth {}  backtracks {}  {:.0f}s",
			m_phase == Phase::Search ? "Searching" : "Verifying",
			pl->getCurrentPercent(), m_stack.size(), m_backtracks, secs).c_str());
	}


	// ------------------------------------------------------------- self tests
	// Verifies the three assumptions the search depends on, so a failure says
	// WHAT is wrong instead of just "no path found".
	bool selfTest(PlayLayer* pl, std::string& err) {
		auto P = [&]() { return pl->m_player1; };

		// A: stepping advances the sim and the step counter
		resetRun(pl);
		float x0 = P()->getPositionX();
		for (int i = 0; i < 10; ++i) simStep(pl, m_dt);
		if (g.stepsRun < 8) {
			err = fmt::format("step counter stuck at {} (processCommands never fires as a full tick)", g.stepsRun);
			return false;
		}
		if (P()->getPositionX() <= x0) { err = "player doesn't move while stepping"; return false; }

		// B: injected input actually changes the player
		auto yAfter = [&](bool press) {
			resetRun(pl);
			if (press) g.pending = 1;
			for (int i = 0; i < 25; ++i) simStep(pl, m_dt);
			return P()->getPositionY();
		};
		float yIdle = yAfter(false);
		bool diedIdle = g.died;
		float yPress = yAfter(true);
		if (diedIdle || g.died) { err = "player died within 25 frames of the start"; return false; }
		if (std::abs(yIdle - yPress) < 0.01f) {
			err = fmt::format("injected input has no effect (y {:.2f} vs {:.2f})", yIdle, yPress);
			return false;
		}

		// C: checkpoint restore is deterministic
		resetRun(pl);
		for (int i = 0; i < 20; ++i) simStep(pl, m_dt);
		int f0 = g.stepsRun;
		auto cp = simSave(pl);
		for (int i = 0; i < 30; ++i) simStep(pl, m_dt);
		float xa = P()->getPositionX(), ya = P()->getPositionY();
		simRestore(pl, cp);
		g.stepsRun = f0;
		for (int i = 0; i < 30; ++i) simStep(pl, m_dt);
		float xb = P()->getPositionX(), yb = P()->getPositionY();
		cp->release();
		if (std::abs(xa - xb) > 0.01f || std::abs(ya - yb) > 0.01f) {
			err = fmt::format("checkpoint restore isn't deterministic (dx={:.3f}, dy={:.3f})", xb - xa, yb - ya);
			return false;
		}
		return true;
	}

	// ---------------------------------------------------- phase 1: obstacles
	void initRun(PlayLayer* pl) {
		if (pl->m_level->isPlatformer())
			return finish("Pathfinder: platformer levels aren't supported", false);
		g.mode = Mode::Search;
		m_levelId = (int64_t)pl->m_level->m_levelID.value();
		m_events.clear();
		{
			std::string err;
			if (!selfTest(pl, err)) return finish("Pathfinder self-test failed: " + err, false);
		}
		m_events.clear();
		resetRun(pl);
		m_obst.build(pl, m_lookahead);
		m_x0 = pl->m_player1->getPositionX();
		log::info("[pathfinder] scanned: {} hazards, {} solids, {} specials -> {} decision zones",
			m_obst.stats.hazards, m_obst.stats.solids, m_obst.stats.special, m_obst.stats.zones);
		m_phase = Phase::Search;
	}

	// ----------------------------------------------------- phase 2: search
	// Depth-first search with backtracking over "keep input" / "toggle input".
	// - Outside decision zones: no branching, no checkpoints.
	// - Inside: checkpoint, try "keep" first, on death restore and try "toggle".
	// - Fully-explored states go into a dead-state memo so they are never re-simulated.
	void searchUnit(PlayLayer* pl) {
		if (g.completed) return beginVerify(pl);
		if (g.died) return backtrack(pl);

		int f = g.stepsRun;
		if (f > kMaxFrames) return finish("Pathfinder: frame limit hit, no path found", false);
		if (f == 90 && pl->m_player1->getPositionX() == m_x0)
			return finish("Pathfinder: player isn't moving after reset (see simStep/resetRun)", false);

		if (f % m_step == 0 && m_obst.needsDecision(pl->m_player1->getPositionX())) {
			uint64_t key = stateKey(pl, f, m_held);
			if (m_dead.count(key)) return backtrack(pl);

			m_stack.push_back({simSave(pl), f, m_held, 1, key, m_events.size()});
			m_maxDepth = std::max(m_maxDepth, m_stack.size());
			if (m_stack.size() > m_maxCp) { // memory cap: drop the oldest alternative
				m_stack.front().cp->release();
				m_stack.erase(m_stack.begin());
			}
		}
		simStep(pl, m_dt);
	}

	void backtrack(PlayLayer* pl) {
		++m_backtracks;
		m_bestPct = std::max(m_bestPct, pl->getCurrentPercent());
		while (!m_stack.empty()) {
			Node& n = m_stack.back();
			if (n.tried >= 2) { // both actions failed -> this state is dead
				m_dead.insert(n.key);
				n.cp->release();
				m_stack.pop_back();
				continue;
			}
			n.tried = 2;
			simRestore(pl, n.cp);
			g.stepsRun = n.frame;
			m_events.resize(n.evCount);
			m_held = !n.held;                       // action 2: toggle input
			m_events.push_back({n.frame, m_held});
			g.pending = m_held ? 1 : 0;
			simStep(pl, m_dt);
			return;
		}
		finish(fmt::format("Pathfinder: search exhausted (furthest {:.1f}%, max depth {}, {} dead states, {} backtracks)",
			m_bestPct, m_maxDepth, m_dead.size(), m_backtracks), false);
	}

	// ---------------------------------------------- phase 3: verify + save
	// The search is only trusted if a clean replay from level start, using the
	// same input path as real playback, actually completes the level.
	void beginVerify(PlayLayer* pl) {
		freeStack();
		g.mode = Mode::Verify;
		m_phase = Phase::Verify;
		resetRun(pl);
	}

	void verifyUnit(PlayLayer* pl) {
		if (g.completed) return save();
		if (g.died) return finish("Pathfinder: verification failed (replay diverged), nothing saved", false);
		if (g.stepsRun > kMaxFrames) return finish("Pathfinder: verification timed out, nothing saved", false);
		simStep(pl, m_dt);
	}

	void save() {
		Macro m;
		m.levelId = m_levelId;
		m.tps = 240;
		m.events = m_events;
		std::string name = m_levelId != 0
			? fmt::format("{}.gdpath", m_levelId)
			: fmt::format("local_{}.gdpath", (uint64_t)std::hash<std::string>{}(
				PlayLayer::get()->m_level->m_levelName));
		auto path = Mod::get()->getSaveDir() / name;
		auto res = utils::file::writeString(path, m.serialize());
		if (res.isErr()) return finish(fmt::format("Pathfinder: couldn't write {}", name), false);
		finish(fmt::format("Path verified 100% - saved {} ({} inputs)", name, m.events.size()), true);
	}
};

// =============================================================================
//  Pause menu buttons
// =============================================================================

class $modify(GDPPause, PauseLayer) {
	void customSetup() {
		PauseLayer::customSetup();
		auto menu = CCMenu::create();
		auto a = CCMenuItemSpriteExtra::create(ButtonSprite::create("Find Path"), this,
			menu_selector(GDPPause::onFindPath));
		auto b = CCMenuItemSpriteExtra::create(ButtonSprite::create("Play Path"), this,
			menu_selector(GDPPause::onPlayPath));
		menu->addChild(a);
		menu->addChild(b);
		menu->alignItemsVerticallyWithPadding(6.f);
		menu->setPosition({70.f, 70.f});
		this->addChild(menu);
	}

	void onFindPath(CCObject*) {
		auto pl = PlayLayer::get();
		if (!pl) return;
		this->onResume(nullptr);
		Searcher::start(pl);
	}

	void onPlayPath(CCObject*) {
		auto pl = PlayLayer::get();
		if (!pl) return;
		int64_t id = (int64_t)pl->m_level->m_levelID.value();
		auto path = Mod::get()->getSaveDir() / fmt::format("{}.gdpath", id);
		auto txt = utils::file::readString(path);
		if (txt.isErr()) {
			Notification::create(fmt::format("No {}.gdpath found", id), NotificationIcon::Error)->show();
			return;
		}
		auto m = Macro::parse(txt.unwrap());
		if (!m) {
			Notification::create("Corrupt .gdpath file", NotificationIcon::Error)->show();
			return;
		}
		s_macro = *m;
		this->onResume(nullptr);
		g.mode = Mode::Play;
		g.events = &s_macro.events;
		g.stepsRun = 0;
		g.cursor = 0;
		pl->resetLevelFromStart();
	}
};
