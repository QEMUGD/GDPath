#include <Geode/Geode.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <imgui-cocos.hpp>
#include <unordered_set>
#include <chrono>
#include <cmath>
#include <cfloat>
#include <climits>
#include <algorithm>
#include "Common.hpp"
#include "Obstacles.hpp"

using namespace geode::prelude;
using namespace gdp;
using Clock = std::chrono::steady_clock;

static Macro s_macro; // macro currently being played back

// One "tick" = one PlayLayer::update call with this dt. We own the clock: the
// game's scheduler can't advance the level while a mode is active, and ticks are
// counted by us (g.stepsRun). The +0.01% stops the game's accumulator rounding
// down to zero physics steps.
static float stepDt() { return 1.0001f / (float)std::max(1, g.tps); }

// =============================================================================
//  Persisted options
// =============================================================================

static void loadOpts() {
	auto m = Mod::get();
	opt.tps = (int)m->getSavedValue<int64_t>("tps", 240);
	opt.limitClicks = m->getSavedValue<bool>("limit-clicks", false);
	opt.maxCps = (int)m->getSavedValue<int64_t>("max-cps", 16);
	opt.lookahead = (float)m->getSavedValue<double>("lookahead", 220.0);
	opt.decisionStep = (int)m->getSavedValue<int64_t>("decision-step", 1);
	opt.scaleStepWithTps = m->getSavedValue<bool>("scale-step", true);
	opt.timeLimit = (int)m->getSavedValue<int64_t>("time-limit", 600);
	opt.maxCheckpoints = (int)m->getSavedValue<int64_t>("max-checkpoints", 2500);
	opt.budgetMs = (int)m->getSavedValue<int64_t>("budget-ms", 10);
	opt.verify = m->getSavedValue<bool>("verify", true);
	opt.autoPlay = m->getSavedValue<bool>("auto-play", false);
}

static void saveOpts() {
	auto m = Mod::get();
	m->setSavedValue<int64_t>("tps", opt.tps);
	m->setSavedValue<bool>("limit-clicks", opt.limitClicks);
	m->setSavedValue<int64_t>("max-cps", opt.maxCps);
	m->setSavedValue<double>("lookahead", opt.lookahead);
	m->setSavedValue<int64_t>("decision-step", opt.decisionStep);
	m->setSavedValue<bool>("scale-step", opt.scaleStepWithTps);
	m->setSavedValue<int64_t>("time-limit", opt.timeLimit);
	m->setSavedValue<int64_t>("max-checkpoints", opt.maxCheckpoints);
	m->setSavedValue<int64_t>("budget-ms", opt.budgetMs);
	m->setSavedValue<bool>("verify", opt.verify);
	m->setSavedValue<bool>("auto-play", opt.autoPlay);
}

static std::string macroNameFor(GJGameLevel* level) {
	int64_t id = (int64_t)level->m_levelID.value();
	if (id != 0) return fmt::format("{}.gdpath", id);
	return fmt::format("local_{}.gdpath", (uint64_t)std::hash<std::string>{}(level->m_levelName));
}

// =============================================================================
//  Hooks
// =============================================================================

class $modify(GDPPlayLayer, PlayLayer) {
	void update(float dt) {
		// While a mode is active, only our driver may advance the level.
		if (g.mode != Mode::Idle && !g.stepping) return;
		PlayLayer::update(dt);
	}

	void destroyPlayer(PlayerObject* p, GameObject* o) {
		if (g.mode == Mode::Search || g.mode == Mode::Verify) { g.died = true; return; } // no death FX, no reset
		PlayLayer::destroyPlayer(p, o);
		if (g.mode == Mode::Play) g.mode = Mode::Idle; // playback ended (died)
	}

	void levelComplete() {
		if (g.mode == Mode::Search || g.mode == Mode::Verify) { g.completed = true; return; }
		if (g.mode == Mode::Play) g.mode = Mode::Idle;
		PlayLayer::levelComplete();
	}

	void onQuit() {
		g.mode = Mode::Idle;
		g.request = Request::None;
		PlayLayer::onQuit();
	}

	void setupHasCompleted();
};

// Experimental: makes the game's physics step match g.tps when it is not 240.
// 2.2's step loop may need more than this (a mid-function patch); the self-test
// measures the real step size and refuses to run if this didn't take effect.
class $modify(GDPBaseLayer, GJBaseGameLayer) {
	float getModifiedDelta(float dt) {
		float original = GJBaseGameLayer::getModifiedDelta(dt);
		if (g.mode != Mode::Idle && g.tps != 240 && static_cast<GJBaseGameLayer*>(PlayLayer::get()) == this)
			return (1.f / (float)g.tps) * std::min(m_gameState.m_timeWarp, 1.f);
		return original;
	}
};

// =============================================================================
//  Simulation adapter (all game-binding calls live here)
// =============================================================================

namespace {
	uint64_t mix(uint64_t h, uint64_t v) {
		return h ^ (v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2));
	}
	uint64_t q(double v) { return (uint64_t)(int64_t)std::llround(v * 1000.0); }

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

	// Apply the input scheduled for tick g.stepsRun.
	void simInject(PlayLayer* pl) {
		if (g.pending >= 0) {
			pl->handleButton(g.pending == 1, 1, true);
			g.pending = -1;
		}
		if ((g.mode != Mode::Search || g.replay) && g.events) {
			auto const& ev = *g.events;
			while (g.cursor < ev.size() && ev[g.cursor].frame <= g.stepsRun) {
				pl->handleButton(ev[g.cursor].down, 1, true);
				++g.cursor;
			}
		}
	}

	// Advance exactly one tick (inject input, update, count).
	void simStep(PlayLayer* pl) {
		simInject(pl);
		g.stepping = true;
		pl->update(stepDt());
		g.stepping = false;
		++g.stepsRun;
	}
}

// =============================================================================
//  Replayer: real-time playback of a .gdpath through the same tick driver
// =============================================================================

class Replayer : public CCNode {
	double m_acc = 0.0;
	bool m_first = true;

	void remove() {
		if (g.mode == Mode::Play) g.mode = Mode::Idle;
		this->retain();
		this->unscheduleUpdate();
		this->removeFromParentAndCleanup(true);
		this->autorelease();
	}

public:
	static void start(PlayLayer* pl) {
		auto r = new Replayer();
		if (r && r->init()) {
			r->autorelease();
			pl->addChild(r, 9999);
			r->scheduleUpdate();
		}
		else CC_SAFE_DELETE(r);
	}

	void update(float realDt) override {
		auto pl = PlayLayer::get();
		if (!pl) return remove();

		if (m_first) { // first tick: reset and take over the clock
			m_first = false;
			pl->resetLevelFromStart();
			g.events = &s_macro.events;
			g.tps = s_macro.tps;
			g.stepsRun = 0;
			g.cursor = 0;
			g.pending = -1;
			g.stepping = false;
			g.mode = Mode::Play;
			return;
		}
		if (g.mode != Mode::Play) return remove();

		m_acc += std::min(realDt, 0.1f) * (double)g.tps;
		int n = 0;
		while (m_acc >= 1.0 && n < 4000 && g.mode == Mode::Play) {
			m_acc -= 1.0;
			++n;
			simStep(pl);
		}
	}
};

static bool startPlayback(PlayLayer* pl, std::string& err) {
	auto name = macroNameFor(pl->m_level);
	auto txt = utils::file::readString(Mod::get()->getSaveDir() / name);
	if (txt.isErr()) { err = fmt::format("No {} found.", name); return false; }
	auto m = Macro::parse(txt.unwrap());
	if (!m) { err = "Corrupt .gdpath file."; return false; }
	s_macro = *m;
	Replayer::start(pl);
	return true;
}

// =============================================================================
//  Searcher: self-test -> obstacle scan -> backtracking search -> verify -> save
// =============================================================================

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
	// options snapshot
	int m_tps = 240;
	float m_lookahead = 220.f;
	int m_step = 1;
	int m_minGap = 0;           // min ticks between presses (click limit), 0 = off
	size_t m_maxCp = 2500;
	double m_limit = 600;
	int m_budget = 10;
	bool m_verify = true;
	bool m_autoPlay = false;
	int m_maxTicks = INT_MAX / 2;
	// checkpoint fallback
	bool m_useCp = true;        // false -> replay-rewind (reset + re-simulate)
	bool m_rewinding = false;
	int m_rewindTarget = 0;
	bool m_rewindHeld = false;
	// state
	int64_t m_levelId = 0;
	float m_x0 = 0.f;
	float m_dxSample = 0.f;
	size_t m_backtracks = 0;
	size_t m_maxDepth = 0;
	float m_bestPct = 0.f;
	CCLabelBMFont* m_label = nullptr;
	Clock::time_point m_t0 = Clock::now();

public:
	static void start(PlayLayer* pl) {
		auto s = new Searcher();
		if (s && s->init()) { s->autorelease(); pl->addChild(s, 9999); }
		else CC_SAFE_DELETE(s);
	}

	~Searcher() {
		freeStack();
		if (g.mode == Mode::Search || g.mode == Mode::Verify) g.mode = Mode::Idle;
	}

private:
	bool init() override {
		if (!CCNode::init()) return false;
		m_tps = std::clamp(opt.tps, 1, 31010);
		m_lookahead = opt.lookahead;
		m_step = std::max(1, opt.decisionStep) * (opt.scaleStepWithTps ? std::max(1, m_tps / 240) : 1);
		m_minGap = opt.limitClicks ? (int)std::ceil((double)m_tps / (double)std::clamp(opt.maxCps, 1, 16)) : 0;
		m_maxCp = (size_t)std::max(100, opt.maxCheckpoints);
		m_limit = (double)std::max(10, opt.timeLimit);
		m_budget = std::clamp(opt.budgetMs, 1, 16);
		m_verify = opt.verify;
		m_autoPlay = opt.autoPlay;
		m_maxTicks = (int)std::min<int64_t>((int64_t)m_tps * 60 * 15, INT_MAX / 2);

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
		for (auto& n : m_stack) if (n.cp) n.cp->release();
		m_stack.clear();
	}

	// Success -> short toast. Failure -> wrapping popup (long text fits) + log.
	void finish(std::string const& msg, bool ok) {
		if (!m_running) return;
		m_running = false;
		log::info("[pathfinder] {}", msg);
		if (ok) Notification::create(msg, NotificationIcon::Success, 4.f)->show();
		else FLAlertLayer::create("Pathfinder", msg, "OK")->show();
		freeStack();
		g.mode = Mode::Idle;
		g.events = nullptr;
		g.replay = false;
		g.tps = 240;
		auto pl = PlayLayer::get();
		if (pl) pl->resetLevelFromStart();
		if (ok && m_autoPlay && pl) {
			std::string e;
			if (!startPlayback(pl, e)) log::warn("[pathfinder] autoplay: {}", e);
		}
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

	// Click limit: a new press must be at least m_minGap ticks after the previous one.
	// (=> never more than maxCps presses in any one second.) Releases are always allowed.
	bool pressAllowed(int f) const {
		if (m_minGap <= 0) return true;
		for (size_t i = m_events.size(); i-- > 0;)
			if (m_events[i].down) return f - m_events[i].frame >= m_minGap;
		return true;
	}
	bool toggleAllowed(int f, bool held) const { return held ? true : pressAllowed(f); }

	// ------------------------------------------------------------------ update
	void update(float) override {
		if (!m_running) return;
		auto pl = PlayLayer::get();
		if (!pl || !pl->m_player1) return finish("Level was closed.", false);
		if (std::chrono::duration<double>(Clock::now() - m_t0).count() > m_limit)
			return finish("Time limit reached, no path found.", false);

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
		m_label->setString(fmt::format("{}  {:.1f}%  depth {}  backtracks {}  {:.0f}s  @{} TPS",
			m_phase == Phase::Search ? "Searching" : "Verifying",
			pl->getCurrentPercent(), m_stack.size(), m_backtracks, secs, m_tps).c_str());
	}

	// ------------------------------------------------------------- self tests
	// Checks the assumptions the search depends on, so a failure says WHAT is wrong.
	bool selfTest(PlayLayer* pl, std::string& err) {
		auto P = [&]() { return pl->m_player1; };

		// A: ticking moves the player; and the requested TPS really changes the step size.
		// Measure the distance covered in ~1/24 s of game time at 240 TPS and at the target TPS.
		auto distanceIn24th = [&](int tps, int& ticksUsed) {
			g.tps = tps;
			resetRun(pl);
			ticksUsed = std::max(1, (int)std::lround(tps / 24.0));
			float x0 = P()->getPositionX();
			for (int i = 0; i < ticksUsed; ++i) simStep(pl);
			return P()->getPositionX() - x0;
		};
		int n240 = 0, nT = 0;
		float d240 = distanceIn24th(240, n240);
		if (d240 <= 0.f) {
			err = fmt::format("The player doesn't move when ticking the game (dx={:.3f}).", d240);
			return false;
		}
		m_dxSample = d240 / (float)n240;
		if (m_tps != 240) {
			float dT = distanceIn24th(m_tps, nT);
			float expect = d240 * ((float)nT / (float)m_tps) * 24.f;
			if (std::abs(dT - expect) > 0.03f * expect + 0.001f) {
				err = fmt::format(
					"{} TPS isn't supported yet: the game's physics step didn't change "
					"(moved {:.3f} units in {} ticks, expected {:.3f}). Use 240 TPS.",
					m_tps, dT, nT, expect);
				return false;
			}
			m_dxSample = dT / (float)nT;
		}
		g.tps = m_tps;

		// B: injected input actually changes the player. Compare y-trajectories tick by
		// tick; dying is fine (an idle wave dies fast) - they only need to diverge first.
		auto trajectory = [&](bool press) {
			std::vector<float> ys;
			resetRun(pl);
			if (press) g.pending = 1;
			int span = std::max(25, m_tps / 10);
			for (int i = 0; i < span && !g.died && !g.completed; ++i) {
				simStep(pl);
				ys.push_back(P()->getPositionY());
			}
			return ys;
		};
		auto idle = trajectory(false);
		auto pressed = trajectory(true);
		size_t n = std::min(idle.size(), pressed.size());
		bool diverged = false;
		for (size_t i = 0; i < n; ++i)
			if (std::abs(idle[i] - pressed[i]) > 0.01f) { diverged = true; break; }
		if (n >= 5 && !diverged) {
			err = fmt::format("Injected input has no effect over {} ticks (y stays {:.2f}).", n, idle.back());
			return false;
		}
		if (n < 5) log::warn("[pathfinder] input self-test skipped: a run ended after {} ticks", n);

		// C: checkpoint restore is deterministic. If not, fall back to replay-rewind
		// (reset + re-simulate), which only needs resets to be deterministic.
		{
			int pre = std::max(20, m_tps / 12), post = std::max(30, m_tps / 8);
			resetRun(pl);
			for (int i = 0; i < pre; ++i) simStep(pl);
			int f0 = g.stepsRun;
			float xSave = P()->getPositionX();
			auto cp = simSave(pl);
			for (int i = 0; i < post; ++i) simStep(pl);
			float xa = P()->getPositionX(), ya = P()->getPositionY();
			simRestore(pl, cp);
			float xRest = P()->getPositionX();
			g.stepsRun = f0;
			for (int i = 0; i < post; ++i) simStep(pl);
			float xb = P()->getPositionX(), yb = P()->getPositionY();
			cp->release();
			if (std::abs(xa - xb) > 0.01f || std::abs(ya - yb) > 0.01f) {
				m_useCp = false;
				log::warn("[pathfinder] checkpoint restore failed: x at save {:.3f}, x right after restore {:.3f}, "
					"run1 end x {:.3f}, run2 end x {:.3f} -> using replay-rewind", xSave, xRest, xa, xb);
				auto runAll = [&]() {
					resetRun(pl);
					for (int i = 0; i < pre + post; ++i) simStep(pl);
					return std::pair<float, float>(P()->getPositionX(), P()->getPositionY());
				};
				auto r1 = runAll();
				auto r2 = runAll();
				if (std::abs(r1.first - r2.first) > 0.01f || std::abs(r1.second - r2.second) > 0.01f) {
					err = fmt::format("Neither checkpoints nor level resets are deterministic "
						"(checkpoint: restored x {:.3f} vs saved x {:.3f}; reset: x {:.3f} vs {:.3f}).",
						xRest, xSave, r1.first, r2.first);
					return false;
				}
			}
		}
		return true;
	}

	// ---------------------------------------------------- phase 1: obstacles
	void initRun(PlayLayer* pl) {
		if (pl->m_level->isPlatformer())
			return finish("Platformer levels aren't supported.", false);
		g.mode = Mode::Search;
		g.tps = m_tps;
		m_levelId = (int64_t)pl->m_level->m_levelID.value();
		m_events.clear();
		{
			std::string err;
			if (!selfTest(pl, err)) return finish("Self-test failed: " + err, false);
		}
		if (!m_useCp)
			Notification::create("Checkpoints unsupported: using slower replay-rewind", NotificationIcon::Warning, 4.f)->show();
		m_events.clear();
		resetRun(pl);
		m_obst.build(pl, m_lookahead);
		m_x0 = pl->m_player1->getPositionX();
		log::info("[pathfinder] self-test ok ({:.3f} units/tick @ {} TPS); scanned {} hazards, {} solids, {} specials -> {} decision zones; step {}, click gap {}",
			m_dxSample, m_tps, m_obst.stats.hazards, m_obst.stats.solids, m_obst.stats.special,
			m_obst.stats.zones, m_step, m_minGap);
		m_phase = Phase::Search;
	}

	// ----------------------------------------------------- phase 2: search
	// Depth-first search with backtracking over "keep input" / "toggle input".
	// - Outside decision zones: no branching, no checkpoints.
	// - Inside: checkpoint, try "keep" first, on death restore and try "toggle".
	// - Click limit: a press that would break the gap is never tried.
	// - Fully-explored states go into a dead-state memo so they are never re-simulated.
	void searchUnit(PlayLayer* pl) {
		if (m_rewinding) { // replay-rewind: re-simulate up to the branch point, then apply the toggle
			if (g.died || g.completed) {
				return finish("Replay-rewind diverged: the level didn't replay the same way twice.", false);
			}
			if (g.stepsRun >= m_rewindTarget) {
				m_rewinding = false;
				g.replay = false;
				m_held = m_rewindHeld;
				m_events.push_back({g.stepsRun, m_held});
				g.pending = m_held ? 1 : 0;
			}
			return simStep(pl);
		}
		if (g.completed) return m_verify ? beginVerify(pl) : save();
		if (g.died) return backtrack(pl);

		int f = g.stepsRun;
		if (f > m_maxTicks) return finish("Tick limit hit, no path found.", false);
		if (f == m_tps / 3 + 30 && pl->m_player1->getPositionX() == m_x0)
			return finish("The player isn't moving after a reset.", false);

		if (f % m_step == 0 && m_obst.needsDecision(pl->m_player1->getPositionX()) && toggleAllowed(f, m_held)) {
			uint64_t key = stateKey(pl, f, m_held);
			if (m_dead.count(key)) return backtrack(pl);

			m_stack.push_back({m_useCp ? simSave(pl) : nullptr, f, m_held, 1, key, m_events.size()});
			m_maxDepth = std::max(m_maxDepth, m_stack.size());
			if (m_useCp && m_stack.size() > m_maxCp) { // memory cap: drop the oldest alternative
				m_stack.front().cp->release();
				m_stack.erase(m_stack.begin());
			}
		}
		simStep(pl);
	}

	void backtrack(PlayLayer* pl) {
		++m_backtracks;
		m_bestPct = std::max(m_bestPct, pl->getCurrentPercent());
		while (!m_stack.empty()) {
			Node& n = m_stack.back();
			if (n.tried >= 2) { // both actions failed -> this state is dead
				m_dead.insert(n.key);
				if (n.cp) n.cp->release();
				m_stack.pop_back();
				continue;
			}
			n.tried = 2;
			m_events.resize(n.evCount);
			if (!toggleAllowed(n.frame, n.held)) continue; // click limit forbids the toggle
			if (m_useCp) {
				simRestore(pl, n.cp);
				g.stepsRun = n.frame;
				m_held = !n.held;                       // action 2: toggle input
				m_events.push_back({n.frame, m_held});
				g.pending = m_held ? 1 : 0;
				simStep(pl);
			}
			else { // replay-rewind: reset and re-simulate up to the branch point
				resetRun(pl);
				g.replay = true;
				m_rewinding = true;
				m_rewindTarget = n.frame;
				m_rewindHeld = !n.held;
			}
			return;
		}
		finish(fmt::format("Search exhausted. Furthest: {:.1f}%, max depth {}, {} dead states, {} backtracks, {:.3f} units/tick @ {} TPS.{}",
			m_bestPct, m_maxDepth, m_dead.size(), m_backtracks, m_dxSample, m_tps,
			std::string(m_minGap > 0 ? " (click limit on - try raising it)" : "") + (m_useCp ? "" : " [replay-rewind mode]")), false);
	}

	// ---------------------------------------------- phase 3: verify + save
	// The search is only trusted if a clean replay from level start, using the
	// same tick driver as real playback, actually completes the level.
	void beginVerify(PlayLayer* pl) {
		freeStack();
		g.mode = Mode::Verify;
		m_phase = Phase::Verify;
		resetRun(pl);
	}

	void verifyUnit(PlayLayer* pl) {
		if (g.completed) return save();
		if (g.died) return finish("Verification failed: the replay diverged from the search. Nothing saved.", false);
		if (g.stepsRun > m_maxTicks) return finish("Verification timed out. Nothing saved.", false);
		simStep(pl);
	}

	void save() {
		Macro m;
		m.levelId = m_levelId;
		m.tps = m_tps;
		m.events = m_events;
		auto name = macroNameFor(PlayLayer::get()->m_level);
		auto res = utils::file::writeString(Mod::get()->getSaveDir() / name, m.serialize());
		if (res.isErr()) return finish(fmt::format("Couldn't write {}", name), false);
		finish(fmt::format("{} Saved {} ({} inputs @ {} TPS)",
			m_verify ? "Verified!" : "Done (unverified).", name, m.events.size(), m_tps), true);
	}
};

// Runs once the level has finished loading: consume a request made on the level page.
void GDPPlayLayer::setupHasCompleted() {
	PlayLayer::setupHasCompleted();
	auto req = g.request;
	g.request = Request::None;
	if (req == Request::Search) {
		Searcher::start(this);
	}
	else if (req == Request::Play) {
		std::string err;
		if (!startPlayback(this, err)) Notification::create(err, NotificationIcon::Error)->show();
	}
}

// =============================================================================
//  Pause menu buttons (use the same options)
// =============================================================================

class $modify(GDPPause, PauseLayer) {
	void customSetup() {
		if (g.mode == Mode::Play) g.mode = Mode::Idle; // pausing cancels playback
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
		this->onResume(nullptr);
		std::string err;
		if (!startPlayback(pl, err)) Notification::create(err, NotificationIcon::Error)->show();
	}
};

// =============================================================================
//  ImGui window on the level page
// =============================================================================

namespace {
	struct PathStatus {
		std::string name;
		double checkedAt = -10.0;
		bool exists = false;
		int inputs = 0;
		int tps = 0;
	};
	PathStatus s_status;

	void refreshStatus(GJGameLevel* level) {
		auto name = macroNameFor(level);
		double now = ImGui::GetTime();
		if (name == s_status.name && now - s_status.checkedAt < 2.0) return;
		s_status = {};
		s_status.name = name;
		s_status.checkedAt = now;
		auto txt = utils::file::readString(Mod::get()->getSaveDir() / name);
		if (txt.isOk()) {
			if (auto m = Macro::parse(txt.unwrap())) {
				s_status.exists = true;
				s_status.inputs = (int)m->events.size();
				s_status.tps = m->tps;
			}
		}
	}

	void tip(char const* text) {
		if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", text);
	}

	void drawGui() {
		auto scene = CCDirector::get()->getRunningScene();
		if (!scene) return;
		auto lil = scene->getChildByType<LevelInfoLayer>(0);
		if (!lil || !lil->m_level) return; // only on a level's page
		auto* level = lil->m_level;

		Options before = opt;

		ImGui::SetNextWindowPos(ImVec2(24.f, 70.f), ImGuiCond_FirstUseEver);
		ImGui::SetNextWindowSize(ImVec2(390.f, 0.f), ImGuiCond_FirstUseEver);
		if (ImGui::Begin("GD Pathfinder")) {
			ImGui::Text("%s  (ID %d)", level->m_levelName.c_str(), (int)level->m_levelID.value());
			bool platformer = level->isPlatformer();
			if (platformer)
				ImGui::TextColored(ImVec4(1.f, 0.55f, 0.3f, 1.f), "Platformer levels aren't supported.");

			ImGui::Spacing();
			if (!platformer && ImGui::Button("Pathfind", ImVec2(-FLT_MIN, 36.f))) {
				saveOpts();
				g.request = Request::Search;
				lil->onPlay(nullptr);
			}
			tip("Opens the level and searches for a path with the options below.");

			refreshStatus(level);
			if (s_status.exists) {
				ImGui::Text("Saved path: %d inputs @ %d TPS", s_status.inputs, s_status.tps);
				if (ImGui::Button("Play saved path", ImVec2(-FLT_MIN, 28.f))) {
					g.request = Request::Play;
					lil->onPlay(nullptr);
				}
			}
			else {
				ImGui::TextDisabled("No saved path for this level yet.");
			}

			ImGui::Separator();
			ImGui::TextUnformatted("Options");

			// --- TPS
			ImGui::InputInt("TPS", &opt.tps, 1, 240);
			if (!ImGui::IsItemActive()) opt.tps = std::clamp(opt.tps, 1, 31010);
			tip("Physics ticks per second the path is searched at. 240 = vanilla (default). Max 31010.\n"
			    "Values other than 240 need the physics hook; a self-test checks it and refuses if it doesn't work.");
			for (int preset : {240, 480, 960, 2400, 31010}) {
				if (ImGui::SmallButton(fmt::format("{}", preset).c_str())) opt.tps = preset;
				ImGui::SameLine();
			}
			ImGui::NewLine();

			// --- click limit
			ImGui::Checkbox("Limit clicks per second", &opt.limitClicks);
			tip("Off by default. When on, presses are spaced so there are never more than Max CPS in one second.");
			if (opt.limitClicks) {
				ImGui::SliderInt("Max CPS", &opt.maxCps, 1, 16);
			}

			ImGui::Checkbox("Verify by replay before saving", &opt.verify);
			tip("Replays the found path from the start and only saves it if it completes the level.");
			ImGui::Checkbox("Play path after saving", &opt.autoPlay);

			// --- advanced
			if (ImGui::CollapsingHeader("Search tuning")) {
				ImGui::SliderFloat("Obstacle lookahead", &opt.lookahead, 60.f, 800.f, "%.0f units");
				tip("How far before an obstacle the search starts considering input changes.");
				ImGui::SliderInt("Decision step", &opt.decisionStep, 1, 8);
				tip("Ticks between possible input changes. 1 = most accurate, higher = faster.");
				ImGui::Checkbox("Scale step with TPS", &opt.scaleStepWithTps);
				tip("Keeps the same time resolution at high TPS so the search stays tractable.");
				ImGui::InputInt("Time limit (s)", &opt.timeLimit, 10, 60);
				if (!ImGui::IsItemActive()) opt.timeLimit = std::clamp(opt.timeLimit, 10, 7200);
				ImGui::InputInt("Max checkpoints", &opt.maxCheckpoints, 100, 1000);
				if (!ImGui::IsItemActive()) opt.maxCheckpoints = std::clamp(opt.maxCheckpoints, 100, 20000);
				tip("Memory cap for the backtracking stack. Lower it on huge levels.");
				ImGui::SliderInt("Search budget (ms/frame)", &opt.budgetMs, 1, 16);
				tip("Higher = faster search but choppier screen.");
				if (ImGui::Button("Reset options")) opt = Options{};
			}

			ImGui::Separator();
			ImGui::TextDisabled("Paths are saved to the mod's save folder as <level id>.gdpath");
		}
		ImGui::End();

		if (!(opt == before)) saveOpts();
	}
}

$on_mod(Loaded) {
	loadOpts();
	ImGuiCocos::get().setup([] {
		auto& style = ImGui::GetStyle();
		style.WindowRounding = 8.f;
		style.FrameRounding = 5.f;
		style.GrabRounding = 5.f;
	}).draw([] {
		drawGui();
	});
}
