// Phase 3: embed style-bit contract as pure functions (no HWND needed).
// Locks the exact GWL_STYLE / GWL_EXSTYLE transforms applyEmbed() applies
// before SetParent — the SetParent order itself is NOT under test here.
// QtGlobal first: Q_OS_WIN gates both the header and this file's tests.
#include "embed/win/embed_style.hpp"

#include <QtGlobal>

#include <gtest/gtest.h>

#ifdef Q_OS_WIN

using mps::host::embed::embedExStyleBits;
using mps::host::embed::embedStyleBits;

namespace
{
	/// A frameless Qt popup window as it looks before embedding.
	LONG_PTR popupStyle()
	{
		return WS_POPUP | WS_CAPTION | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU | WS_BORDER | WS_DLGFRAME | WS_VISIBLE
			   | WS_CLIPSIBLINGS;
	}

	LONG_PTR popupExStyle()
	{
		return WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_DLGMODALFRAME | WS_EX_STATICEDGE | WS_EX_TOOLWINDOW | WS_EX_APPWINDOW;
	}
} // namespace

TEST(EmbedStyle, AddsChildAndTabStop)
{
	// A plain style gains WS_CHILD.
	const LONG_PTR plain = WS_VISIBLE;
	const LONG_PTR styled = embedStyleBits(plain);
	EXPECT_NE(styled & WS_CHILD, 0);
	// Untouched bits survive.
	EXPECT_NE(styled & WS_VISIBLE, 0);
	// Documented quirk (locked as-is, faithful to the pre-extraction code):
	// WS_TABSTOP (0x00010000) shares its bit with WS_MAXIMIZEBOX, and the
	// decoration strip clears WS_MAXIMIZEBOX — so the net result never has
	// the bit. Same value, different meaning: only a WS_POPUP context can
	// tell them apart.
	EXPECT_EQ(styled & WS_TABSTOP, 0);
	EXPECT_EQ(styled & WS_MAXIMIZEBOX, 0);
}

TEST(EmbedStyle, StripsFrameDecorations)
{
	const LONG_PTR styled = embedStyleBits(popupStyle());
	EXPECT_EQ(styled & WS_POPUP, 0);
	EXPECT_EQ(styled & WS_CAPTION, 0);
	EXPECT_EQ(styled & WS_THICKFRAME, 0);
	EXPECT_EQ(styled & WS_MINIMIZEBOX, 0);
	EXPECT_EQ(styled & WS_MAXIMIZEBOX, 0);
	EXPECT_EQ(styled & WS_SYSMENU, 0);
	EXPECT_EQ(styled & WS_BORDER, 0);
	EXPECT_EQ(styled & WS_DLGFRAME, 0);
	// The popup remains visible + child + tabstop.
	EXPECT_NE(styled & WS_CHILD, 0);
	EXPECT_NE(styled & WS_VISIBLE, 0);
}

TEST(EmbedStyle, StripsExStyleEdges)
{
	const LONG_PTR ex = embedExStyleBits(popupExStyle());
	EXPECT_EQ(ex & WS_EX_WINDOWEDGE, 0);
	EXPECT_EQ(ex & WS_EX_CLIENTEDGE, 0);
	EXPECT_EQ(ex & WS_EX_DLGMODALFRAME, 0);
	EXPECT_EQ(ex & WS_EX_STATICEDGE, 0);
	EXPECT_EQ(ex & WS_EX_TOOLWINDOW, 0);
	// Unrelated extended bits survive.
	EXPECT_NE(ex & WS_EX_APPWINDOW, 0);
}

TEST(EmbedStyle, Idempotent)
{
	// Applying the transform twice yields the same bits (re-embedding a
	// client that is already styled must not change anything).
	const LONG_PTR once = embedStyleBits(popupStyle());
	const LONG_PTR twice = embedStyleBits(once);
	EXPECT_EQ(once, twice);
	const LONG_PTR exOnce = embedExStyleBits(popupExStyle());
	const LONG_PTR exTwice = embedExStyleBits(exOnce);
	EXPECT_EQ(exOnce, exTwice);
}

#else

// Non-Windows builds compile nothing here (embed_style.hpp is empty there).

#endif
