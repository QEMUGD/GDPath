#pragma once
#include "Common.hpp"
#include <algorithm>

namespace gdp {

// Phase 1: look at the level before searching.
// Every non-decoration, non-trigger object contributes an x-interval
// [minX - lookahead, maxX + margin]. Merged, these are the "decision zones":
// outside them the player has nothing to react to, so the search never
// branches (no checkpoints, no backtracking) and just advances the sim.
class ObstacleMap {
public:
	struct Stats { size_t hazards = 0, solids = 0, special = 0, zones = 0; };
	Stats stats;

	void build(GJBaseGameLayer* gl, float lookahead) {
		using namespace geode::prelude;
		m_zones.clear();
		stats = {};
		std::vector<std::pair<float, float>> raw;

		for (auto obj : CCArrayExt<GameObject*>(gl->m_objects)) {
			if (!obj) continue;
			switch (obj->m_objectType) {
				case GameObjectType::Decoration:
				case GameObjectType::Modifier:
					continue;
				case GameObjectType::Hazard:
					++stats.hazards; break;
				case GameObjectType::Solid:
				case GameObjectType::Slope:
					++stats.solids; break;
				default:
					++stats.special; break; // pads, rings, portals, ...
			}
			auto r = obj->getObjectRect();
			raw.emplace_back(r.getMinX() - lookahead, r.getMaxX() + 30.f);
		}

		std::sort(raw.begin(), raw.end());
		for (auto const& iv : raw) {
			if (!m_zones.empty() && iv.first <= m_zones.back().second)
				m_zones.back().second = std::max(m_zones.back().second, iv.second);
			else
				m_zones.push_back(iv);
		}
		stats.zones = m_zones.size();
	}

	bool needsDecision(float x) const {
		auto it = std::upper_bound(m_zones.begin(), m_zones.end(), x,
			[](float v, auto const& z) { return v < z.first; });
		if (it == m_zones.begin()) return false;
		--it;
		return x <= it->second;
	}

private:
	std::vector<std::pair<float, float>> m_zones;
};

} // namespace gdp
