#ifndef __MPS_HOST_INTERNAL_DRAG_SNAP_H__
#define __MPS_HOST_INTERNAL_DRAG_SNAP_H__

// Internal (Phase 3): the drag snap probe moved out of ShellApp's public
// header. The only callers are library-internal (shell_window.cpp,
// tab_drag_controller.cpp); consumers resolve snap behavior through the
// tab lifecycle, never by probing zones themselves.

#include "snap_zone.hpp"

#include <QPoint>

namespace mps::host::drag
{
	/// Live snap-zone probe for drag release positions (drag-to-top maximize).
	/// Merging into another shell's strip always wins over snapping — callers
	/// that already resolved a strip target must not consult this.
	/// Aero-snap style probe for drags that run inside the OLE DoDragDrop loop,
	/// where the system never performs its own snap.
	[[nodiscard]] snap::Result dragSnapZoneAt(QPoint globalPos);
} // namespace mps::host::drag

#endif // __MPS_HOST_INTERNAL_DRAG_SNAP_H__
