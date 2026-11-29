# Writes the version numbers from Version.hpp as a header the Windows resource
# script (resources/harpia.rc) can include. Run at BUILD time (cmake -P) by the
# custom command in CMakeLists.txt, so bumping the patch number never needs a
# re-configure: Version.hpp itself cannot be included by rc.exe, which does not
# understand its C++ half.
#
#   cmake -DVERSION_HPP=<path>/Version.hpp -DOUT=<path>/harpia_version_rc.h -P harpia-rc-version.cmake

include("${CMAKE_CURRENT_LIST_DIR}/HarpiaVersion.cmake")
harpia_read_version("${VERSION_HPP}")

set(_text "// Generated from Version.hpp by cmake/harpia-rc-version.cmake. Do not edit.
#define HARPIA_RC_VERSION ${HARPIA_VERSION_MAJOR},${HARPIA_VERSION_MINOR},${HARPIA_VERSION_PATCH},0
#define HARPIA_RC_VERSION_STR \"${HARPIA_VERSION_MAJOR}.${HARPIA_VERSION_MINOR}.${HARPIA_VERSION_PATCH}\"
")

# Only rewritten when it changes, so an unchanged version does not recompile the
# resources.
set(_old "")
if(EXISTS "${OUT}")
  file(READ "${OUT}" _old)
endif()
if(NOT _old STREQUAL _text)
  file(WRITE "${OUT}" "${_text}")
endif()
