# Core library link-line guard (Phase 0 dependency law).
#
# mps_host / mps_client / mps_ipc / mps_ipc_qt are shell-framework libraries:
# they may depend on Qt and Protobuf only. They must never link QThemeEngine
# or QFluentRibbon — the appearance stack belongs to demos/ or Volition.
#
# The check reads the actual target_link_libraries() arguments through the
# LINK_LIBRARIES / INTERFACE_LINK_LIBRARIES target properties, so comments in
# CMake sources can never satisfy or fool it (a commented-out
# QThemeEngine::engine line is not an argument and is not seen here).
#
# demos/CMakeLists.txt and tests/ are not core targets and are exempt by
# construction: the Demo may link QTE/QFR (MPS_DEV_EMBED_QTE / _QFR).
#
# Failure is a configure-time FATAL_ERROR: the build never reaches the linker
# with a violated dependency law.

function(mps_assert_core_links_isolated)
	set(_mps_core_targets mps_host mps_client mps_ipc mps_ipc_qt)
	set(_mps_forbidden
		"QThemeEngine"
		"qte_engine"
		"QFluentRibbon"
		"qfr_ribbon"
	)
	foreach(_mps_target IN LISTS _mps_core_targets)
		if(NOT TARGET ${_mps_target})
			continue()
		endif()
		foreach(_prop LINK_LIBRARIES INTERFACE_LINK_LIBRARIES)
			get_target_property(_mps_items ${_mps_target} ${_prop})
			if(NOT _mps_items)
				continue()
			endif()
			foreach(_mps_item IN LISTS _mps_items)
				foreach(_mps_bad IN LISTS _mps_forbidden)
					if(_mps_item MATCHES "${_mps_bad}")
						message(FATAL_ERROR
							"Dependency law violation: core target '${_mps_target}' links '${_mps_item}' (found in ${_prop}).\n"
							"Core mps_* libraries must not link the appearance stack (QThemeEngine / QFluentRibbon).\n"
							"Put the integration into demos/ (MPS_DEV_EMBED_QTE / MPS_DEV_EMBED_QFR) or Volition instead."
						)
					endif()
				endforeach()
			endforeach()
		endforeach()
	endforeach()
endfunction()
