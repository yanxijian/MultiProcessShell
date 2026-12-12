# Phase 3 acceptance, made repeatable: the drag/embed implementation headers
# must NOT resolve from the consumer include surface (src/host, src/common,
# src/ipc_qt, src/client roots), and must exist in their internal locations
# (so a rename cannot silently disable this probe). File-resolution level —
# a full compile-level probe still needs a manual MSVC environment.
#
# Fails (FATAL_ERROR) when any forbidden header reappears on the public
# surface or any internal header goes missing.

set(_forbidden_public
	"tab_drag_controller.hpp"
	"tear_out_preview.hpp"
	"snap_zone.hpp"
	"embed_container.hpp"
)

set(_public_dirs
	"${MPS_ROOT}/src/host"
	"${MPS_ROOT}/src/common"
	"${MPS_ROOT}/src/ipc_qt"
	"${MPS_ROOT}/src/client"
)

set(_required_internal
	"${MPS_ROOT}/src/host/internal/tab_drag_controller.hpp"
	"${MPS_ROOT}/src/host/internal/tab_drag_controller.cpp"
	"${MPS_ROOT}/src/host/internal/tear_out_preview.hpp"
	"${MPS_ROOT}/src/host/internal/tear_out_preview.cpp"
	"${MPS_ROOT}/src/host/internal/snap_zone.hpp"
	"${MPS_ROOT}/src/host/embed/win/embed_container.hpp"
	"${MPS_ROOT}/src/host/embed/win/embed_style.hpp"
)

foreach(_header IN LISTS _forbidden_public)
	foreach(_dir IN LISTS _public_dirs)
		if(EXISTS "${_dir}/${_header}")
			message(FATAL_ERROR
				"Public header surface violation: '${_header}' resolves from '${_dir}'. "
				"It must live in src/host/internal/ (or embed/win, private) only — "
				"consumers must not be able to include it."
			)
		endif()
	endforeach()
endforeach()

foreach(_path IN LISTS _required_internal)
	if(NOT EXISTS "${_path}")
		message(FATAL_ERROR
			"Public header probe is stale: '${_path}' no longer exists. "
			"Update tests/public_header_probe.cmake to the current layout."
		)
	endif()
endforeach()

message(STATUS "public header probe: drag/embed headers are not consumer-includable")
