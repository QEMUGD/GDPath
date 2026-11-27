#pragma once
#include <Geode/Geode.hpp>
#include <sstream>
#include <optional>
#include <vector>
#include <string>

namespace gdp {

// ---------------------------------------------------------------- macro file
struct PathEvent {
	int frame;  // physics step index (0 = first step after level reset)
	bool down;  // true = press, false = release
};

struct Macro {
	int64_t levelId = 0;
	int tps = 240;
	std::vector<PathEvent> events;

	std::string serialize() const {
		std::string s = fmt::format("GDPATH 1\nlevel {}\ntps {}\nevents {}\n", levelId, tps, events.size());
		for (auto const& e : events) s += fmt::format("{} {}\n", e.frame, e.down ? 1 : 0);
		return s;
	}

	static std::optional<Macro> parse(std::string const& text) {
		std::istringstream in(text);
		std::string tag, key;
		int version = 0;
		Macro m;
		size_t n = 0;
		if (!(in >> tag >> version) || tag != "GDPATH" || version != 1) return std::nullopt;
		if (!(in >> key >> m.levelId) || key != "level") return std::nullopt;
		if (!(in >> key >> m.tps) || key != "tps") return std::nullopt;
		if (!(in >> key >> n) || key != "events") return std::nullopt;
		m.events.reserve(n);
		for (size_t i = 0; i < n; ++i) {
			PathEvent e{};
			int d = 0;
			if (!(in >> e.frame >> d)) return std::nullopt;
			e.down = d != 0;
			m.events.push_back(e);
		}
		return m;
	}
};

// ------------------------------------------------------------- shared state
enum class Mode { Idle, Search, Verify, Play };
enum class Request { None, Search, Play }; // set by the level-page GUI, consumed when the PlayLayer is ready

// User options (edited in the ImGui window, persisted in the mod's save data).
struct Options {
	int tps = 240;                  // 1..31010
	bool limitClicks = false;       // off by default
	int maxCps = 16;                // 1..16 (only used when limitClicks)
	float lookahead = 220.f;        // units before an obstacle where branching starts
	int decisionStep = 1;           // ticks between possible input changes
	bool scaleStepWithTps = true;   // keep the same time granularity at high TPS
	int timeLimit = 600;            // seconds
	int maxCheckpoints = 2500;
	int budgetMs = 10;              // search time per rendered frame
	bool verify = true;             // replay-verify before saving
	bool autoPlay = false;          // play the path after it is saved
	bool operator==(Options const&) const = default;
};
inline Options opt;

struct Shared {
	Mode mode = Mode::Idle;
	bool stepping = false;            // true while the searcher is driving PlayLayer::update
	bool died = false;                // set by destroyPlayer hook (search/verify)
	bool completed = false;           // set by levelComplete hook (search/verify)
	int pending = -1;                 // search: -1 none, 0 release, 1 press (applied at next physics step)
	int stepsRun = 0;                 // physics steps since level reset (counted in processCommands)
	size_t cursor = 0;                // verify/play: next event to apply
	int tps = 240;                    // ticks per second currently in effect
	bool replay = false;              // search: re-inject recorded events (replay-rewind)
	Request request = Request::None; // pending request from the level-page GUI
	std::vector<PathEvent> const* events = nullptr;
};

inline Shared g;

} // namespace gdp
