#include "drag_snap.hpp"

#include <QGuiApplication>
#include <QScreen>

namespace mps::host::drag
{
	snap::Result dragSnapZoneAt(QPoint globalPos)
	{
		const QScreen* screen = QGuiApplication::screenAt(globalPos);
		if (!screen)
		{
			return {};
		}
		// Native Aero arms at ~1px; a few px makes the zone forgiving.
		constexpr int kSnapEdgeThickness = 12;
		return snap::zoneAt(globalPos, screen->availableGeometry(), kSnapEdgeThickness);
	}
} // namespace mps::host::drag
