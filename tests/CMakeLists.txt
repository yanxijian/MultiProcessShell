# Protocol / framing unit tests (M0) + detachable tab-strip rule tests.
# Optional M4b: Python Hello over QLocalServer (needs Qt + Python + protobuf).

add_test(
  NAME mps_public_header_probe
  COMMAND ${CMAKE_COMMAND} -DMPS_ROOT=${MPS_ROOT} -P ${CMAKE_CURRENT_SOURCE_DIR}/public_header_probe.cmake
)
set_tests_properties(mps_public_header_probe PROPERTIES
  FIXTURES_SETUP mps_public_headers
)

add_executable(mps_ipc_tests
  test_frame.cpp
  test_envelope.cpp
)

target_link_libraries(mps_ipc_tests
  PRIVATE
    mps::ipc
    GTest::gtest_main
)

include(GoogleTest)
# On Windows shared builds, POST_BUILD discovery runs before DLL copy-beside and
# fails with 0xc0000135. Discover at ctest time after the full build finishes.
if(WIN32 AND MPS_BUILD_SHARED)
  gtest_discover_tests(mps_ipc_tests DISCOVERY_MODE PRE_TEST)
else()
  gtest_discover_tests(mps_ipc_tests)
endif()

if(WIN32 AND MPS_BUILD_SHARED)
  add_custom_command(TARGET mps_ipc_tests POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:mps_ipc> $<TARGET_FILE_DIR:mps_ipc_tests>
    COMMENT "Copy mps_ipc.dll beside mps_ipc_tests"
    VERBATIM
  )
  mps_copy_protobuf_runtime(mps_ipc_tests)
endif()

add_executable(mps_tab_strip_tests
  test_tab_strip_mru.cpp
  test_tab_strip_yield.cpp
  test_tab_strip_tearout.cpp
  test_tab_strip_lifecycle.cpp
  test_tab_embed_map.cpp
  test_heartbeat_policy.cpp
  test_drag_hit.cpp
)

target_link_libraries(mps_tab_strip_tests
  PRIVATE
    mps::tab_strip
    GTest::gtest_main
)

gtest_discover_tests(mps_tab_strip_tests)

# Invoke timeout / session callback contract. Drives a real QLocalSocket pair
# through ClientSession; links mps_host (and transitively Qt Widgets).
if(TARGET mps::host)
  add_executable(mps_session_tests
    test_client_session_invoke.cpp
  )

  target_link_libraries(mps_session_tests
    PRIVATE
      mps::host
      GTest::gtest_main
  )

  if(WIN32 AND MPS_BUILD_SHARED)
    add_custom_command(TARGET mps_session_tests POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:mps_host> $<TARGET_FILE_DIR:mps_session_tests>
      COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:mps_ipc_qt> $<TARGET_FILE_DIR:mps_session_tests>
      COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:mps_ipc> $<TARGET_FILE_DIR:mps_session_tests>
      COMMENT "Copy mps_host/ipc DLLs beside mps_session_tests"
      VERBATIM
    )
    mps_copy_protobuf_runtime(mps_session_tests)
    gtest_discover_tests(mps_session_tests DISCOVERY_MODE PRE_TEST)
  else()
    gtest_discover_tests(mps_session_tests)
  endif()
endif()

# Phase 0 lock: framework-reserved Invoke methods ("theme.set",
# "shell.set_tab_title") are handled by the framework and never reach the
# product InvokeHandler. Loopback QLocalServer pairs only — no QProcess, no
# real client executable (offscreen platform is pinned in main()).
if(TARGET mps::client AND TARGET mps::host)
  add_executable(mps_reserved_methods_tests
    test_client_reserved_methods.cpp
  )

  target_link_libraries(mps_reserved_methods_tests
    PRIVATE
      mps::client
      mps::host
      GTest::gtest
      Qt6::Core
      Qt6::Network
      Qt6::Widgets
  )
  set_target_properties(mps_reserved_methods_tests PROPERTIES AUTOMOC ON)

  if(WIN32 AND MPS_BUILD_SHARED)
    add_custom_command(TARGET mps_reserved_methods_tests POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:mps_host> $<TARGET_FILE_DIR:mps_reserved_methods_tests>
      COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:mps_client> $<TARGET_FILE_DIR:mps_reserved_methods_tests>
      COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:mps_ipc_qt> $<TARGET_FILE_DIR:mps_reserved_methods_tests>
      COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:mps_ipc> $<TARGET_FILE_DIR:mps_reserved_methods_tests>
      COMMENT "Copy mps_* DLLs beside mps_reserved_methods_tests"
      VERBATIM
    )
    mps_copy_protobuf_runtime(mps_reserved_methods_tests)
    gtest_discover_tests(mps_reserved_methods_tests DISCOVERY_MODE PRE_TEST)
  else()
    gtest_discover_tests(mps_reserved_methods_tests)
  endif()
endif()

# Phase 1b lock: QueryCloseSubWindow honors ContentView::queryClose() — Deny
# keeps the tab, Allow closes it, an unknown tab defaults to Allow. Loopback
# QLocalServer pairs only — no QProcess (offscreen platform pinned in main()).
if(TARGET mps::client)
  add_executable(mps_query_close_tests
    test_query_close.cpp
  )

  target_link_libraries(mps_query_close_tests
    PRIVATE
      mps::client
      GTest::gtest
      Qt6::Core
      Qt6::Network
      Qt6::Widgets
  )
  set_target_properties(mps_query_close_tests PROPERTIES AUTOMOC ON)

  if(WIN32 AND MPS_BUILD_SHARED)
    add_custom_command(TARGET mps_query_close_tests POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:mps_client> $<TARGET_FILE_DIR:mps_query_close_tests>
      COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:mps_ipc_qt> $<TARGET_FILE_DIR:mps_query_close_tests>
      COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:mps_ipc> $<TARGET_FILE_DIR:mps_query_close_tests>
      COMMENT "Copy mps_* DLLs beside mps_query_close_tests"
      VERBATIM
    )
    mps_copy_protobuf_runtime(mps_query_close_tests)
    gtest_discover_tests(mps_query_close_tests DISCOVERY_MODE PRE_TEST)
  else()
    gtest_discover_tests(mps_query_close_tests)
  endif()
endif()

# Pure geometry rule tests for the frameless caption hit module
# (QtCore + GTest only — no Host, no widgets, no windows.h).
# Guarded like mps_tests_m4b_hello: the no-Qt protocol job configures tests
# without Qt, where Qt6::Core does not exist.
if(TARGET Qt6::Core)
  add_executable(mps_caption_hit_tests
    test_caption_hit.cpp
  )

  target_include_directories(mps_caption_hit_tests
    PRIVATE
      "${MPS_ROOT}/src/host"
  )

  target_link_libraries(mps_caption_hit_tests
    PRIVATE
      Qt6::Core
      GTest::gtest_main
  )

  # Same discovery caveat as mps_tests_m4b_hello: build-time discovery cannot
  # load Qt DLLs beside the exe on Windows shared builds.
  if(WIN32 AND MPS_BUILD_SHARED)
    gtest_discover_tests(mps_caption_hit_tests DISCOVERY_MODE PRE_TEST)
  else()
    gtest_discover_tests(mps_caption_hit_tests)
  endif()

  # Pure geometry rule tests for the drag snap zone (QtCore + GTest only).
  add_executable(mps_snap_zone_tests
    test_snap_zone.cpp
  )

  target_include_directories(mps_snap_zone_tests
    PRIVATE
      "${MPS_ROOT}/src/host_internal"
  )

  target_link_libraries(mps_snap_zone_tests
    PRIVATE
      Qt6::Core
      GTest::gtest_main
  )

  if(WIN32 AND MPS_BUILD_SHARED)
    gtest_discover_tests(mps_snap_zone_tests DISCOVERY_MODE PRE_TEST)
  else()
    gtest_discover_tests(mps_snap_zone_tests)
  endif()

  # Phase 3: embed style-bit contract as pure functions (Win32 constants,
  # no HWND). Windows only, like the embed implementation itself.
  if(WIN32)
    add_executable(mps_embed_style_tests
      test_embed_style.cpp
    )

    target_include_directories(mps_embed_style_tests
      PRIVATE
        "${MPS_ROOT}/src/host_embed"
    )

    target_link_libraries(mps_embed_style_tests
      PRIVATE
        Qt6::Core
        GTest::gtest_main
    )

    # Same discovery caveat as the other Windows shared-build tests: the
    # discovery exe needs the Qt runtime, only resolvable at ctest time.
    gtest_discover_tests(mps_embed_style_tests DISCOVERY_MODE PRE_TEST)
  endif()
endif()

# Theme wire protocol mapping (Phase B3): light/dark/hc/system acceptance and
# rejection. Header-only inline (QtCore + GTest, no Host, no QProcess).
if(TARGET Qt6::Core)
  add_executable(mps_theme_scheme_tests
    test_theme_scheme.cpp
  )
  target_include_directories(mps_theme_scheme_tests
    PRIVATE
      "${MPS_ROOT}/src/ipc_qt"
  )
  target_link_libraries(mps_theme_scheme_tests
    PRIVATE
      Qt6::Core
      GTest::gtest_main
  )
  if(WIN32 AND MPS_BUILD_SHARED)
    gtest_discover_tests(mps_theme_scheme_tests DISCOVERY_MODE PRE_TEST)
  else()
    gtest_discover_tests(mps_theme_scheme_tests)
  endif()
endif()

# Offline Python frame/Envelope tests (no Qt). Skip if protobuf module missing.
# Prefer an explicit PYTHON override (same env var test_m4b_python_hello.cpp
# honors for its QProcess): on GitHub Windows runners PATH resolution can land
# on a python without the protobuf module (e.g. the WindowsApps stub shadowing
# the setup-python tool-cache install), so CI pins the interpreter explicitly.
if(EXISTS "$ENV{PYTHON}")
  set(MPS_PYTHON "$ENV{PYTHON}" CACHE FILEPATH "Python for offline frame/Envelope tests")
else()
  find_program(MPS_PYTHON NAMES python python3)
endif()
if(MPS_PYTHON)
  add_test(
    NAME m4b_python_frame_envelope
    COMMAND "${MPS_PYTHON}" "${MPS_ROOT}/clients/python/test_frame_envelope.py"
  )
  set_tests_properties(m4b_python_frame_envelope PROPERTIES
    WORKING_DIRECTORY "${MPS_ROOT}/clients/python"
  )
endif()

if(TARGET mps::ipc_qt)
  add_executable(mps_tests_m4b_hello
    test_m4b_python_hello.cpp
  )
  target_compile_definitions(mps_tests_m4b_hello
    PRIVATE
      MPS_SOURCE_DIR="${MPS_ROOT}"
  )
  target_link_libraries(mps_tests_m4b_hello
    PRIVATE
      mps::ipc_qt
      GTest::gtest_main
      Qt6::Core
      Qt6::Network
  )
  set_target_properties(mps_tests_m4b_hello PROPERTIES AUTOMOC ON)
  if(WIN32 AND MPS_BUILD_SHARED)
    add_custom_command(TARGET mps_tests_m4b_hello POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:mps_ipc> $<TARGET_FILE_DIR:mps_tests_m4b_hello>
      COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:mps_ipc_qt> $<TARGET_FILE_DIR:mps_tests_m4b_hello>
      COMMENT "Copy mps_ipc*.dll beside mps_tests_m4b_hello"
      VERBATIM
    )
    mps_copy_protobuf_runtime(mps_tests_m4b_hello)
    # Do not bake PATH into the test ENVIRONMENT: CTest treats ';' as a list
    # separator and truncates PATH, which breaks finding python.exe / Qt DLLs.
    gtest_discover_tests(mps_tests_m4b_hello DISCOVERY_MODE PRE_TEST)
  else()
    gtest_discover_tests(mps_tests_m4b_hello)
  endif()
endif()
