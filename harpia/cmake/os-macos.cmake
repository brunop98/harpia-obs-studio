include("${CMAKE_CURRENT_LIST_DIR}/HarpiaVersion.cmake")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/Version.hpp")
harpia_read_version("${CMAKE_CURRENT_SOURCE_DIR}/Version.hpp")

set(HARPIA_MACOS_MINIMUM_VERSION "13.0")
if(CMAKE_OSX_DEPLOYMENT_TARGET VERSION_GREATER HARPIA_MACOS_MINIMUM_VERSION)
  set(HARPIA_MACOS_MINIMUM_VERSION "${CMAKE_OSX_DEPLOYMENT_TARGET}")
endif()

set(_harpia_bundle_id "io.github.brunop98.harpia")
set(_harpia_version "${HARPIA_VERSION_MAJOR}.${HARPIA_VERSION_MINOR}.${HARPIA_VERSION_PATCH}")
set(_harpia_entitlements "${CMAKE_CURRENT_LIST_DIR}/macos/Harpia.entitlements")
get_property(_harpia_obs_plugins GLOBAL PROPERTY OBS_MODULES_ENABLED)

set_target_properties(libobs libobs-opengl PROPERTIES XCODE_ATTRIBUTE_DYLIB_INSTALL_NAME_BASE "@rpath")

set_target_properties(
  harpia-recorder
  PROPERTIES
    OUTPUT_NAME Harpia
    MACOSX_BUNDLE TRUE
    MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_LIST_DIR}/macos/Info.plist.in"
    MACOSX_BUNDLE_GUI_IDENTIFIER "${_harpia_bundle_id}"
    MACOSX_BUNDLE_SHORT_VERSION_STRING "${_harpia_version}"
    MACOSX_BUNDLE_BUNDLE_VERSION "${HARPIA_VERSION_PATCH}"
    XCODE_ATTRIBUTE_PRODUCT_BUNDLE_IDENTIFIER "${_harpia_bundle_id}"
    XCODE_ATTRIBUTE_LD_RUNPATH_SEARCH_PATHS "@executable_path/../Frameworks"
    XCODE_ATTRIBUTE_GENERATE_INFOPLIST_FILE NO
    XCODE_EMBED_FRAMEWORKS "libobs;libobs-opengl"
    XCODE_EMBED_FRAMEWORKS_REMOVE_HEADERS_ON_COPY YES
    XCODE_EMBED_FRAMEWORKS_CODE_SIGN_ON_COPY YES
    XCODE_EMBED_PLUGINS "${_harpia_obs_plugins}"
    XCODE_EMBED_PLUGINS_CODE_SIGN_ON_COPY YES
)

# The prebuilt Qt archive ships frameworks and plugins without macdeployqt.
cmake_path(SET _harpia_qt_prefix NORMALIZE "${Qt6_DIR}/../../..")
set(_harpia_plugin_binaries "")
foreach(_plugin IN LISTS _harpia_obs_plugins)
  list(APPEND _harpia_plugin_binaries "$<TARGET_BUNDLE_DIR_NAME:${_plugin}>/Contents/MacOS/$<TARGET_FILE_NAME:${_plugin}>")
endforeach()
add_custom_target(
  harpia-macos-bundle ALL
  COMMAND
    "${CMAKE_COMMAND}"
    "-DAPP=$<TARGET_BUNDLE_DIR:harpia-recorder>"
    "-DOUTPUT_DIR=${CMAKE_BINARY_DIR}/rundir/$<CONFIG>"
    "-DQT_PREFIX=${_harpia_qt_prefix}"
    "-DOBS_DEPS_LIB_DIR=$<TARGET_FILE_DIR:FFmpeg::avcodec>"
    "-DOBS_PLUGIN_BINARIES=${_harpia_plugin_binaries}"
    "-DMUX_HELPER=$<TARGET_FILE:obs-ffmpeg-mux>"
    "-DRENDERER_NAME=$<TARGET_FILE_NAME:libobs-opengl>"
    "-DEMOJI_PACK=${CMAKE_CURRENT_SOURCE_DIR}/resources/emoji/noto-emoji.pack"
    "-DAPP_ICON=${CMAKE_CURRENT_SOURCE_DIR}/resources/harpia.icns"
    "-DENTITLEMENTS=${_harpia_entitlements}"
    "-DSIGNING_IDENTITY=${OBS_CODESIGN_IDENTITY}"
    -P "${CMAKE_CURRENT_LIST_DIR}/macos/BundleHarpia.cmake"
  DEPENDS harpia-recorder
  COMMENT "Assembling and signing Harpia.app"
  VERBATIM
)
