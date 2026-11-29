# Required modules and helper processes are loaded at runtime rather than
# linked into the recorder. Keep explicit build dependencies so a targeted
# harpia-recorder build also populates its runtime folder on a clean checkout.
include_guard(GLOBAL)

function(harpia_add_runtime_dependencies target)
  set(_harpia_runtime_targets
      # The graphics backend is itself a module, not a libobs link dependency.
      # Without it the video engine fails with OBS_VIDEO_MODULE_NOT_FOUND (-5).
      libobs-d3d11
      libobs-opengl
      # The ffmpeg muxer starts this helper process to write recordings.
      obs-ffmpeg
      obs-ffmpeg-mux
      obs-filters
      obs-x264
      obs-nvenc
      obs-qsv11
      # Hardware encoders probe their device using these helper executables.
      obs-nvenc-test
      obs-amf-test
      obs-qsv-test
      win-capture
      win-wasapi
      win-dshow
      mac-capture
      mac-avcapture
      linux-capture
      linux-pipewire
      linux-pulseaudio
      linux-v4l2
  )
  foreach(_dep IN LISTS _harpia_runtime_targets)
    if(TARGET ${_dep})
      add_dependencies(${target} ${_dep})
    endif()
  endforeach()
endfunction()

# Refresh the Windows renderer even when its own POST_BUILD copy is skipped.
# Remove legacy OBS OpenGL files from runtime directories reused for packaging.
function(harpia_stage_graphics_runtime target directory)
  if(NOT TARGET libobs-d3d11)
    return()
  endif()

  add_custom_target(
    ${target}-graphics-runtime
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${directory}"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "$<TARGET_FILE:libobs-d3d11>" "${directory}"
    COMMAND "${CMAKE_COMMAND}" -E rm -f "${directory}/libobs-opengl.dll" "${directory}/libobs-opengl.pdb"
    DEPENDS libobs-d3d11
    COMMENT "Staging Harpia Direct3D 11 renderer"
    VERBATIM
  )
  add_dependencies(${target} ${target}-graphics-runtime)
endfunction()
