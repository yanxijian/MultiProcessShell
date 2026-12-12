#ifndef __MPS_HOST_INTERNAL_SHELL_WINDOW_PAINT_UTIL_H__
#define __MPS_HOST_INTERNAL_SHELL_WINDOW_PAINT_UTIL_H__

// Internal (Phase 4, shell_window slice 1): small paint helpers shared by the
// shell_window compilation units. Moved verbatim from shell_window.cpp's
// anonymous namespace when the tab-strip slice split off.

#include <QColor>
#include <QPalette>
#include <QString>
#include <QWidget>

namespace mps::host
{
	/// Window frame stroke. Prefer theme hint; dark falls back to Fluent `button.border`.
	[[nodiscard]] inline QColor windowFrameStroke(const QColor& fill, const QColor& hint = QColor())
	{
		const bool dark = fill.lightness() < 128;
		QColor border = hint.isValid() ? hint : QColor();
		if (!border.isValid())
		{
			// Match QPushButton chrome (`button.border` in Fluent packs).
			border = dark ? QColor(0x3f, 0x3f, 0x3f) : QColor(0xd1, 0xd1, 0xd1);
		}
		border.setAlpha(255);
		return border;
	}

	/// Same stroke as QThemeStyle QPushButton (`button.border` in Fluent packs).
	[[nodiscard]] inline QColor homeTabStroke(const QColor& windowFill)
	{
		return windowFrameStroke(windowFill);
	}

	/// Tab bar separator — quieter than Home tab / window frame.
	[[nodiscard]] inline QColor softDividerStroke(const QColor& fill)
	{
		const int g = fill.lightness() < 128 ? fill.lightness() + 28 : fill.lightness() - 18;
		const int v = qBound(0, g, 255);
		return QColor(v, v, v);
	}

	inline void clearStyleSheet(QWidget* widget)
	{
		if (widget && !widget->styleSheet().isEmpty())
		{
			widget->setStyleSheet(QString());
		}
	}

	inline void applyPaletteFill(QWidget* widget, const QPalette& pal, QPalette::ColorRole role)
	{
		if (!widget)
		{
			return;
		}
		clearStyleSheet(widget);
		widget->setPalette(pal);
		widget->setBackgroundRole(role);
		widget->setAutoFillBackground(true);
	}
} // namespace mps::host

#endif // __MPS_HOST_INTERNAL_SHELL_WINDOW_PAINT_UTIL_H__

