cmake_minimum_required(VERSION 3.28...3.30)

# Harpia records a region of the screen through the crop filter, and that is
# the only filter it uses -- so it is the only one built. (The colour, keying,
# audio and noise-suppression filters, with the RNNoise / SpeexDSP
# dependencies they needed, were removed from this tree.)

add_library(obs-filters MODULE)
add_library(OBS::filters ALIAS obs-filters)

target_sources(obs-filters PRIVATE crop-filter.c obs-filters.c)

target_link_libraries(obs-filters PRIVATE OBS::libobs $<$<PLATFORM_ID:Windows>:OBS::w32-pthreads>)

# The crop shader resolves its shared color include beside itself.
set(color_effect "${CMAKE_SOURCE_DIR}/libobs/data/color.effect")
if(OS_MACOS)
  target_sources(obs-filters PRIVATE "${color_effect}")
  set_property(SOURCE "${color_effect}" PROPERTY MACOSX_PACKAGE_LOCATION Resources)
else()
  set(filters_data_dir "${OBS_DATA_DESTINATION}/obs-plugins/obs-filters")
  set(filters_rundir "${OBS_OUTPUT_DIR}/$<CONFIG>/${filters_data_dir}")
  add_custom_command(
    OUTPUT "${filters_rundir}/color.effect"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${filters_rundir}"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${color_effect}" "${filters_rundir}/color.effect"
    DEPENDS "${color_effect}"
    VERBATIM
  )
  add_custom_target(obs-filters-color-effect DEPENDS "${filters_rundir}/color.effect")
  add_dependencies(obs-filters obs-filters-color-effect)
  install(FILES "${color_effect}" DESTINATION "${filters_data_dir}" COMPONENT Runtime)
endif()

if(OS_WINDOWS)
  configure_file(cmake/windows/obs-module.rc.in obs-filters.rc)
  target_sources(obs-filters PRIVATE obs-filters.rc)
endif()

set_target_properties_obs(obs-filters PROPERTIES FOLDER plugins PREFIX "")
