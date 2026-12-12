#ifndef __MPS_HOST_EMBED_EMBED_STYLE_H__
#define __MPS_HOST_EMBED_EMBED_STYLE_H__

// Phase 3: the GWL_STYLE / GWL_EXSTYLE transforms EmbedContainer::applyEmbed()
// applies before SetParent, extracted as pure functions so the bit contract is
// unit-testable without a real HWND. Windows-only (Win32 style constants).

// QtGlobal FIRST: it defines Q_OS_WIN, which gates the whole header body.
#include <QtGlobal>

#ifdef Q_OS_WIN

#include <windows.h>

namespace mps::host::embed
{
	/// Style bits a client window must carry after embedding: WS_CHILD (so
	/// SetParent parents it into the container). WS_TABSTOP is set first but
	/// shares its bit (0x00010000) with WS_MAXIMIZEBOX, which the decoration
	/// strip below clears — the NET result has no TAB bit. Faithful to the
	/// pre-extraction code; locked by tests/test_embed_style.cpp.
	[[nodiscard]] inline LONG_PTR embedStyleBits(LONG_PTR style)
	{
		style |= WS_CHILD | WS_TABSTOP;
		style &= ~(WS_POPUP | WS_CAPTION | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU | WS_BORDER | WS_DLGFRAME);
		return style;
	}

	/// Extended bits after embedding: every edge / chrome / tool-window
	/// decoration is stripped — the container owns the frame.
	[[nodiscard]] inline LONG_PTR embedExStyleBits(LONG_PTR exStyle)
	{
		exStyle &= ~(WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_DLGMODALFRAME | WS_EX_STATICEDGE | WS_EX_TOOLWINDOW);
		return exStyle;
	}
} // namespace mps::host::embed

#endif // Q_OS_WIN

#endif // __MPS_HOST_EMBED_EMBED_STYLE_H__
