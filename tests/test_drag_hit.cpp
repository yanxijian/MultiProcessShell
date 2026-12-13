// Pure Z-order drag hit-test rule: "first containing window stops the walk".
// No Qt, no Win32 — the platform layer builds candidates and calls decideDragHit.

#include "drag_hit.hpp"

#include <gtest/gtest.h>

namespace
{
	using mps::drag_hit::HitCandidate;
	using mps::drag_hit::HitOutcome;

	HitCandidate mine(std::uintptr_t hwnd, int x, int y, int w, int h, int tbX, int tbY, int tbW, int tbH)
	{
		HitCandidate c;
		c.hwnd = hwnd;
		c.frameX = x;
		c.frameY = y;
		c.frameW = w;
		c.frameH = h;
		c.tabBarX = tbX;
		c.tabBarY = tbY;
		c.tabBarW = tbW;
		c.tabBarH = tbH;
		c.isMine = true;
		return c;
	}

	HitCandidate ext(std::uintptr_t hwnd, int x, int y, int w, int h)
	{
		HitCandidate c;
		c.hwnd = hwnd;
		c.frameX = x;
		c.frameY = y;
		c.frameW = w;
		c.frameH = h;
		c.isOpaqueExternal = true;
		return c;
	}
} // namespace

TEST(DragHit, TopMostMineOverStripReturnsShell)
{
	const std::vector<HitCandidate> topDown{
		mine(0x11, 0, 0, 200, 100, 0, 0, 200, 30),
		mine(0x22, 0, 0, 200, 100, 0, 0, 200, 30),
	};
	std::uintptr_t hit = 0;
	EXPECT_EQ(mps::drag_hit::decideDragHit(topDown, 50, 15, &hit), HitOutcome::Shell);
	EXPECT_EQ(hit, std::uintptr_t(0x11));
}

TEST(DragHit, ExternalOnTopOccludes)
{
	const std::vector<HitCandidate> topDown{
		ext(0x99, 0, 0, 200, 100),
		mine(0x11, 0, 0, 200, 100, 0, 0, 200, 30),
	};
	std::uintptr_t hit = 0;
	EXPECT_EQ(mps::drag_hit::decideDragHit(topDown, 50, 15, &hit), HitOutcome::Occluded);
	EXPECT_EQ(hit, std::uintptr_t(0));
}

TEST(DragHit, TopMostMineNotOverStripShadowsBelow)
{
	// The top shell contains the point but NOT in its tab strip; it must shadow
	// the shell below rather than letting the walk fall through.
	const std::vector<HitCandidate> topDown{
		mine(0x11, 0, 0, 200, 100, 0, 0, 200, 20),  // strip only 0..20, point at y=60
		mine(0x22, 0, 0, 200, 100, 0, 0, 200, 100), // would match if the walk fell through
	};
	std::uintptr_t hit = 0;
	EXPECT_EQ(mps::drag_hit::decideDragHit(topDown, 50, 60, &hit), HitOutcome::None);
	EXPECT_EQ(hit, std::uintptr_t(0));
}

TEST(DragHit, NoContainingWindowReturnsNone)
{
	const std::vector<HitCandidate> topDown{
		mine(0x11, 0, 0, 100, 100, 0, 0, 100, 30),
	};
	std::uintptr_t hit = 0;
	EXPECT_EQ(mps::drag_hit::decideDragHit(topDown, 150, 15, &hit), HitOutcome::None);
	EXPECT_EQ(hit, std::uintptr_t(0));
}

TEST(DragHit, SkipsNonContainingCandidates)
{
	// The top candidate does not contain the point; the walk reaches the second.
	const std::vector<HitCandidate> topDown{
		mine(0x11, 0, 0, 100, 100, 0, 0, 100, 30),
		mine(0x22, 100, 0, 100, 100, 100, 0, 100, 30),
	};
	std::uintptr_t hit = 0;
	EXPECT_EQ(mps::drag_hit::decideDragHit(topDown, 150, 15, &hit), HitOutcome::Shell);
	EXPECT_EQ(hit, std::uintptr_t(0x22));
}

TEST(DragHit, ClearsHitHwndOnNone)
{
	const std::vector<HitCandidate> topDown{
		mine(0x11, 0, 0, 100, 100, 0, 0, 100, 30),
	};
	std::uintptr_t hit = 0xdeadbeef;
	EXPECT_EQ(mps::drag_hit::decideDragHit(topDown, 150, 15, &hit), HitOutcome::None);
	EXPECT_EQ(hit, std::uintptr_t(0));
}
