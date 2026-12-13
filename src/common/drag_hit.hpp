#ifndef __MPS_DRAG_HIT_H__
#define __MPS_DRAG_HIT_H__

// Pure Z-order drag hit-test rule (no Qt, no Win32). The platform layer walks
// the real top-level Z order and feeds candidates top-most first; this decides
// the outcome for a screen point.
//
// The walk stops at the first window that contains the point:
//   - opaque external -> Occluded (never merge through an overlaying app)
//   - mine + point in tab strip -> Shell (sets *hitHwnd)
//   - mine + point NOT in tab strip -> None (that shell shadows whatever is below)
//   - no containing window -> None
//
// "Excluded" windows (the floating drag visuals) are filtered out by the
// platform layer before building the list; this rule never sees them.

#include <cstdint>
#include <vector>

namespace mps::drag_hit
{
	struct HitCandidate
	{
		std::uintptr_t hwnd = 0;
		// Physical frame rect (screen coords).
		int frameX = 0;
		int frameY = 0;
		int frameW = 0;
		int frameH = 0;
		// Tab-strip hot rect (screen coords); only meaningful when isMine.
		int tabBarX = 0;
		int tabBarY = 0;
		int tabBarW = 0;
		int tabBarH = 0;
		bool isMine = false;
		bool isOpaqueExternal = false;
	};

	enum class HitOutcome
	{
		None,	  // no containing window, or top-most mine is not over its strip
		Occluded, // an opaque external window covers the point
		Shell,	  // top-most mine is over its tab strip
	};

	inline bool contains(int x, int y, int rx, int ry, int rw, int rh)
	{
		return rw > 0 && rh > 0 && x >= rx && y >= ry && x < rx + rw && y < ry + rh;
	}

	inline HitOutcome decideDragHit(const std::vector<HitCandidate>& topDown, int screenX, int screenY, std::uintptr_t* hitHwnd)
	{
		if (hitHwnd)
		{
			*hitHwnd = 0;
		}
		for (const HitCandidate& c : topDown)
		{
			if (!contains(screenX, screenY, c.frameX, c.frameY, c.frameW, c.frameH))
			{
				continue;
			}
			// First containing window decides; never look below it.
			if (c.isOpaqueExternal)
			{
				return HitOutcome::Occluded;
			}
			if (c.isMine)
			{
				if (contains(screenX, screenY, c.tabBarX, c.tabBarY, c.tabBarW, c.tabBarH))
				{
					if (hitHwnd)
					{
						*hitHwnd = c.hwnd;
					}
					return HitOutcome::Shell;
				}
				return HitOutcome::None;
			}
			// Transparent external candidate (platform layer should have filtered
			// it out): skip defensively and keep walking.
		}
		return HitOutcome::None;
	}
} // namespace mps::drag_hit

#endif // __MPS_DRAG_HIT_H__
