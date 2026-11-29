cmake_minimum_required(VERSION 3.28)

if(NOT IS_ABSOLUTE "${OUTPUT_DIR}" OR NOT EXISTS "${APP}/Contents/Info.plist")
  message(FATAL_ERROR "An Xcode-built Harpia.app and an absolute output directory are required")
endif()

set(_stage "${OUTPUT_DIR}/.harpia-stage")
set(_app "${_stage}/Harpia.app")
file(REMOVE_RECURSE "${_stage}")
file(MAKE_DIRECTORY "${_stage}")
execute_process(COMMAND /usr/bin/ditto "${APP}" "${_app}" COMMAND_ERROR_IS_FATAL ANY)

set(_contents "${_app}/Contents")
set(_frameworks "${_contents}/Frameworks")
set(_plugins "${_contents}/PlugIns")
set(_resources "${_contents}/Resources")
set(_executables "${_contents}/MacOS/Harpia" "${_contents}/MacOS/obs-ffmpeg-mux")
file(MAKE_DIRECTORY "${_resources}")
execute_process(
  COMMAND /usr/bin/ditto "${MUX_HELPER}" "${_contents}/MacOS/obs-ffmpeg-mux"
  COMMAND_ERROR_IS_FATAL ANY
)
file(COPY "${EMOJI_PACK}" "${APP_ICON}" DESTINATION "${_resources}")
file(WRITE "${_resources}/qt.conf" "[Paths]\nPrefix = .\nPlugins = PlugIns\n")

# Include the linked Qt frameworks and the frameworks used by the multimedia
# and SVG plugins.
set(_libraries "${_frameworks}/libobs.framework/libobs" "${_frameworks}/${RENDERER_NAME}")
foreach(_name Core Concurrent Gui Multimedia Network OpenGL Svg Widgets)
  file(COPY "${QT_PREFIX}/lib/Qt${_name}.framework"
       DESTINATION "${_frameworks}" PATTERN "Headers" EXCLUDE PATTERN "Modules" EXCLUDE
  )
  list(APPEND _libraries "${_frameworks}/Qt${_name}.framework/Qt${_name}")
endforeach()

# The OBS dependency archive uses unversioned @rpath install names. Copy
# through its symlinks so no aliases point outside the app.
# The bundled libavformat links RIST, SRT and mbedTLS.
set(_dylibs "")
foreach(_name IN ITEMS avcodec avfilter avformat avutil swresample swscale x264 rist srt mbedcrypto mbedtls mbedx509)
  set(_file "lib${_name}.dylib")
  file(COPY_FILE "${OBS_DEPS_LIB_DIR}/${_file}" "${_frameworks}/${_file}")
  list(APPEND _dylibs "${_frameworks}/${_file}")
endforeach()

file(COPY "${QT_PREFIX}/plugins/platforms/libqcocoa.dylib" DESTINATION "${_plugins}/platforms")
foreach(_group iconengines imageformats multimedia networkinformation styles tls)
  file(GLOB _group_dylibs "${QT_PREFIX}/plugins/${_group}/*.dylib")
  if(_group_dylibs)
    file(COPY ${_group_dylibs} DESTINATION "${_plugins}/${_group}")
  endif()
endforeach()
file(GLOB_RECURSE _qt_plugins "${_plugins}/*.dylib")

set(_obs_modules "")
foreach(_file IN LISTS OBS_PLUGIN_BINARIES)
  list(APPEND _obs_modules "${_plugins}/${_file}")
endforeach()
foreach(_file IN ITEMS "${_frameworks}/libobs.framework/Resources/default.effect"
                        "${_plugins}/obs-filters.plugin/Contents/Resources/crop_filter.effect"
                        "${_plugins}/obs-filters.plugin/Contents/Resources/color.effect"
                        "${_plugins}/multimedia/libdarwinmediaplugin.dylib")
  if(NOT EXISTS "${_file}")
    message(FATAL_ERROR "Required resource missing from Harpia.app: ${_file}")
  endif()
endforeach()

# Check the staged binaries for missing and development-machine dependencies.
function(check_bundle_binary binary)
  execute_process(COMMAND /usr/bin/otool -L "${binary}" OUTPUT_VARIABLE _links COMMAND_ERROR_IS_FATAL ANY)
  string(REPLACE "\n" ";" _links "${_links}")
  get_filename_component(_loader "${binary}" DIRECTORY)
  foreach(_line IN LISTS _links)
    if(NOT _line MATCHES "^[ \t]+(.+) \\(compatibility version ")
      continue()
    endif()
    set(_dependency "${CMAKE_MATCH_1}")
    if(_dependency MATCHES "^(/System/Library/|/usr/lib/|/Library/Apple/System/Library/)")
      continue()
    elseif(_dependency MATCHES "^@rpath/(.+)$")
      set(_location "${_frameworks}/${CMAKE_MATCH_1}")
    elseif(_dependency MATCHES "^@loader_path/(.+)$")
      set(_location "${_loader}/${CMAKE_MATCH_1}")
    elseif(_dependency MATCHES "^@executable_path/(.+)$")
      set(_location "${_contents}/MacOS/${CMAKE_MATCH_1}")
    else()
      message(FATAL_ERROR "${binary} links outside Harpia.app: ${_dependency}")
    endif()
    cmake_path(IS_PREFIX _contents "${_location}" NORMALIZE _in_bundle)
    if(NOT _in_bundle OR NOT EXISTS "${_location}")
      message(FATAL_ERROR "${binary} has an unresolved bundle dependency: ${_dependency}")
    endif()
  endforeach()
endfunction()

foreach(_file IN LISTS _executables _libraries _dylibs _qt_plugins _obs_modules)
  check_bundle_binary("${_file}")
endforeach()
foreach(_exe IN LISTS _executables)
  execute_process(COMMAND /usr/bin/otool -l "${_exe}" OUTPUT_VARIABLE _commands COMMAND_ERROR_IS_FATAL ANY)
  string(FIND "${_commands}" "path @executable_path/../Frameworks " _runpath)
  if(_runpath EQUAL -1)
    message(FATAL_ERROR "${_exe} is missing the Frameworks runpath")
  endif()
endforeach()

if(NOT SIGNING_IDENTITY)
  set(SIGNING_IDENTITY "-")
endif()
set(_sign_args --force --sign "${SIGNING_IDENTITY}")
if(NOT SIGNING_IDENTITY STREQUAL "-")
  list(APPEND _sign_args --options runtime --timestamp)
endif()
file(GLOB _nested_bundles "${_frameworks}/*.framework" "${_plugins}/*.plugin")
foreach(_file IN ITEMS ${_dylibs} ${_qt_plugins} ${_nested_bundles}
                        "${_frameworks}/${RENDERER_NAME}" "${_contents}/MacOS/obs-ffmpeg-mux")
  execute_process(COMMAND /usr/bin/codesign ${_sign_args} "${_file}" COMMAND_ERROR_IS_FATAL ANY)
endforeach()
execute_process(
  COMMAND /usr/bin/codesign ${_sign_args} --entitlements "${ENTITLEMENTS}" "${_app}"
  COMMAND_ERROR_IS_FATAL ANY
)
execute_process(COMMAND /usr/bin/codesign --verify --deep --strict "${_app}" COMMAND_ERROR_IS_FATAL ANY)

set(_output "${OUTPUT_DIR}/Harpia.app")
file(REMOVE_RECURSE "${_output}")
file(RENAME "${_app}" "${_output}")
file(REMOVE_RECURSE "${_stage}")
message(STATUS "Harpia.app assembled at ${_output}")
