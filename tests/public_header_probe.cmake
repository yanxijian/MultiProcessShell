# Phase 3 acceptance, made repeatable: the drag/embed implementation headers
# must NOT resolve from the consumer include surface. Since Phase 4-tail the
# implementation directories (src/host_internal/, src/host_embed/) live
# OUTSIDE every PUBLIC include root, so neither the bare names NOR any
# subpath can resolve — this probe recurses the public roots to keep that
# true, and asserts the private copies still exist (a rename cannot silently
# disable the probe).
#
# Fails (FATAL_ERROR) when any forbidden header reappears anywhere under the
# public roots or any private header goes missing.

set(_forbidden_public
	"tab_drag_controller.hpp"
	"tear_out_preview.hpp"
	"snap_zone.hpp"
	"embed_container.hpp"
)

set(_public_roots
	"${MPS_ROOT}/src/host"
	"${MPS_ROOT}/src/common"
	"${MPS_ROOT}/src/ipc_qt"
	"${MPS_ROOT}/src/client"
)

set(_required_private
	"${MPS_ROOT}/src/host_internal/tab_drag_controller.hpp"
	"${MPS_ROOT}/src/host_internal/tab_drag_controller.cpp"
	"${MPS_ROOT}/src/host_internal/tear_out_preview.hpp"
	"${MPS_ROOT}/src/host_internal/tear_out_preview.cpp"
	"${MPS_ROOT}/src/host_internal/snap_zone.hpp"
	"${MPS_ROOT}/src/host_internal/drag_snap.hpp"
	"${MPS_ROOT}/src/host_internal/drag_snap.cpp"
	"${MPS_ROOT}/src/host_embed/embed_container.hpp"
	"${MPS_ROOT}/src/host_embed/embed_container.cpp"
	"${MPS_ROOT}/src/host_embed/embed_style.hpp"
)

foreach(_header IN LISTS _forbidden_public)
	foreach(_root IN LISTS _public_roots)
		file(GLOB_RECURSE _hits "${_root}/*${_header}")
		foreach(_hit IN LISTS _hits)
			message(FATAL_ERROR
				"Public header surface violation: '${_header}' resolves as '${_hit}'. "
				"It must live under src/host_internal/ or src/host_embed/ (outside every "
				"PUBLIC include root) — consumers must not be able to include it, at any subpath."
			)
		endforeach()
	endforeach()
endforeach()

foreach(_path IN LISTS _required_private)
	if(NOT EXISTS "${_path}")
		message(FATAL_ERROR
			"Public header probe is stale: '${_path}' no longer exists. "
			"Update tests/public_header_probe.cmake to the current layout."
		)
	endif()
endforeach()

message(STATUS "public header probe: drag/embed headers are not consumer-includable at any subpath")
