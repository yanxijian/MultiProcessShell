if(MPS_BUILD_SHARED)
  add_library(mps_host SHARED
    caption_hit.hpp
    caption_hit_win.cpp
    caption_hit_win.hpp
    client_session.cpp
    client_session.hpp
    ../host_internal/drag_snap.cpp
    ../host_internal/drag_snap.hpp
    ../host_internal/snap_zone.hpp
    ../host_internal/tab_drag_controller.cpp
    ../host_internal/tab_drag_controller.hpp
    ../host_internal/tear_out_preview.cpp
    ../host_internal/tear_out_preview.hpp
    shell_app.cpp
    shell_app.hpp
    shell_window.cpp
    shell_window.hpp
    shell_window_chrome.cpp
    shell_window_embed.cpp
    shell_window_tabs.cpp
    theme_origin.hpp
    win_capture.cpp
    win_capture.hpp
    tab_info.hpp
    ../host_embed/embed_container.cpp
    ../host_embed/embed_container.hpp
    ../host_embed/embed_style.hpp
  )
else()
  add_library(mps_host STATIC
    caption_hit.hpp
    caption_hit_win.cpp
    caption_hit_win.hpp
    client_session.cpp
    client_session.hpp
    ../host_internal/drag_snap.cpp
    ../host_internal/drag_snap.hpp
    ../host_internal/snap_zone.hpp
    ../host_internal/tab_drag_controller.cpp
    ../host_internal/tab_drag_controller.hpp
    ../host_internal/tear_out_preview.cpp
    ../host_internal/tear_out_preview.hpp
    shell_app.cpp
    shell_app.hpp
    shell_window.cpp
    shell_window.hpp
    shell_window_chrome.cpp
    shell_window_embed.cpp
    shell_window_tabs.cpp
    theme_origin.hpp
    win_capture.cpp
    win_capture.hpp
    tab_info.hpp
    ../host_embed/embed_container.cpp
    ../host_embed/embed_container.hpp
    ../host_embed/embed_style.hpp
  )
endif()
add_library(mps::host ALIAS mps_host)

target_include_directories(mps_host
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
    $<BUILD_INTERFACE:${MPS_GENERATED_INCLUDE_DIR}>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
  # Phase 4-tail: the drag/embed implementation directories live OUTSIDE every
  # PUBLIC include root (src/host_internal/, src/host_embed/) — consumers
  # cannot reach them, not even via subpaths. Library sources resolve them
  # through these PRIVATE entries only.
  PRIVATE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../host_internal>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/../host_embed>
)

target_link_libraries(mps_host
  PUBLIC
    mps::ipc_qt
    mps::tab_strip
    Qt6::Core
    Qt6::Gui
    Qt6::Widgets
    Qt6::Network
)

set_target_properties(mps_host PROPERTIES
  OUTPUT_NAME mps_host
  EXPORT_NAME host
  AUTOMOC ON
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
)
if(MPS_BUILD_SHARED AND WIN32)
  set_target_properties(mps_host PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS ON)
endif()

generate_export_header(mps_host
  BASE_NAME MPS_HOST
  EXPORT_MACRO_NAME MPS_HOST_EXPORT
  EXPORT_FILE_NAME "${MPS_GENERATED_INCLUDE_DIR}/mps/mps_host_export.hpp"
)

if(WIN32)
  target_link_libraries(mps_host PUBLIC user32 gdi32 PRIVATE dwmapi)
endif()
if(APPLE)
  enable_language(OBJCXX)
  target_sources(mps_host PRIVATE shell_window_cocoa.mm)
  target_link_libraries(mps_host PUBLIC "-framework AppKit" "-framework QuartzCore")
elseif(UNIX)
  # qpa/qplatformwindow.h: apply the rounded clip in native pixels (skip QHighDpi
  # per-rect scaling that coarsens setMask on fractional DPI).
  target_link_libraries(mps_host PRIVATE Qt6::GuiPrivate)
endif()

# Host library UI strings only (not demos). English source + translations/mps_*.ts.
find_package(Qt6 REQUIRED COMPONENTS LinguistTools)
set(MPS_HOST_TS_FILES "${MPS_ROOT}/translations/mps_zh_CN.ts")
set(MPS_QM_FILES "" CACHE INTERNAL "Generated MPS host .qm files" FORCE)
qt_add_lrelease(mps_host
  TS_FILES ${MPS_HOST_TS_FILES}
  QM_FILES_OUTPUT_VARIABLE MPS_QM_FILES
)
set(MPS_QM_FILES "${MPS_QM_FILES}" CACHE INTERNAL "Generated MPS host .qm files" FORCE)
