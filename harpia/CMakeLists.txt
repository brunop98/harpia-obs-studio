cmake_minimum_required(VERSION 3.28...3.30)

# Harpia Recorder — a minimal screen recorder built directly on the libobs
# backend. It reuses OBS's capture/encoder/output plugins but ships its own
# small Qt frontend instead of the full OBS Studio UI.

option(ENABLE_HARPIA_XA1 "Build Harpia's XA1 remote audio integration" ON)
option(ENABLE_HARPIA_YTDLP "Build Harpia's yt-dlp video download integration" ON)

# Multimedia provides the editor's voiceover microphone capture (QAudioSource).
# OpenGL provides the offscreen GPU shader pipeline (post-processing effects);
find_package(Qt6 REQUIRED Widgets Gui Multimedia OpenGL Network)

# FFmpeg (bundled with OBS deps) is used to extract clip thumbnails.
find_package(FFmpeg REQUIRED COMPONENTS avcodec avformat avutil swscale swresample avfilter)

if(NOT TARGET OBS::libobs)
  add_subdirectory("${CMAKE_SOURCE_DIR}/libobs" libobs)
endif()

# QuickJS runs the per-clip transform scripts. It is vendored (MIT) rather than
# taken from Qt's Qml module, because the trimmed obs-deps Qt used for the
# Windows builds ships no Qml — see third_party/quickjs/README.harpia.md.
add_subdirectory(third_party/quickjs)

add_executable(harpia-recorder)
add_executable(OBS::harpia ALIAS harpia-recorder)

target_link_libraries(
  harpia-recorder
  PRIVATE
    OBS::libobs
    Qt::Widgets
    # QLocalServer/QLocalSocket, for the single-instance lock. This adds no new
    # file to the Windows package: Qt6Multimedia already links Qt6Network, so
    # the DLL is deployed either way. Worth checking rather than assuming -- a
    # release once shipped a Qt6Concurrent.dll that would not load, and the app
    # did not start at all.
    Qt::Network
    Qt::Gui
    Qt::Multimedia
    Qt::OpenGL
    FFmpeg::avcodec
    FFmpeg::avformat
    FFmpeg::avutil
    FFmpeg::swscale
    FFmpeg::swresample
    FFmpeg::avfilter
)

target_link_libraries(harpia-recorder PRIVATE harpia-quickjs)
target_compile_definitions(harpia-recorder PRIVATE HARPIA_HAVE_QJS=1)

set_target_properties(
  harpia-recorder
  PROPERTIES AUTOMOC TRUE AUTOUIC TRUE AUTORCC TRUE AUTOGEN_PARALLEL AUTO
)

target_compile_definitions(harpia-recorder PRIVATE QT_ENABLE_STRICT_MODE_UP_TO=0xFF0000)

target_include_directories(harpia-recorder PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")

# Provide the graphics-module library file names to the app, exactly as the OBS
# frontend does, so ObsContext can pass the right renderer to obs_reset_video.
foreach(graphics_library IN ITEMS opengl d3d11)
  string(TOUPPER ${graphics_library} graphics_library_U)
  if(TARGET OBS::libobs-${graphics_library})
    target_compile_definitions(
      harpia-recorder
      PRIVATE
        DL_${graphics_library_U}="$<$<PLATFORM_ID:Darwin>:@executable_path/../Frameworks/>$<$<IF:$<PLATFORM_ID:Windows,Darwin>,TARGET_FILE_NAME,TARGET_SONAME_FILE_NAME>:OBS::libobs-${graphics_library}>"
    )
  else()
    target_compile_definitions(harpia-recorder PRIVATE DL_${graphics_library_U}="")
  endif()
endforeach()

target_sources(
  harpia-recorder
  PRIVATE
    main.cpp
    AppName.hpp
    Version.hpp
    # Qt resource bundle (embeds the window/taskbar icon); AUTORCC compiles it.
    resources/resources.qrc
    core/Logger.cpp
    core/Logger.hpp
    core/ObsContext.cpp
    core/ObsContext.hpp
    core/AudioManager.cpp
    core/AudioManager.hpp
    # "PC audio from": only these apps, or all but one (Windows process loopback).
    core/AppAudioSource.cpp
    core/AppAudioSource.hpp
    core/PcAudioApps.hpp
    core/AudioFileWriter.cpp
    core/AudioFileWriter.hpp
    core/AudioOnlyRecorder.cpp
    core/AudioOnlyRecorder.hpp
    core/AudioTap.hpp
    core/AutoPause.hpp
    core/AutoSplitSettings.hpp
    core/RecordingParts.hpp
    core/GlobalHotkeys.cpp
    core/GlobalHotkeys.hpp
    core/CrashGuard.cpp
    core/CrashGuard.hpp
    core/ObsChannel.hpp
    core/ObsOutputs.hpp
    core/CaptureManager.cpp
    core/CaptureManager.hpp
    core/EncoderFactory.cpp
    core/DiskSpace.hpp
    core/EncoderFactory.hpp
    core/RecordingController.cpp
    core/RecordingController.hpp
    core/FollowMouse.cpp
    core/FollowMouse.hpp
    core/MultiArea.hpp
    core/VideoStatus.hpp
    core/GraphicsModuleDiagnostics.hpp
    core/ZoomMode.hpp
    core/ModeCapabilities.hpp
    core/CompositionGuides.hpp
    core/SpotlightFx.hpp
    core/ShortcutConflicts.hpp
    core/RegionWatch.cpp
    core/RegionWatch.hpp
    core/Remuxer.cpp
    core/Remuxer.hpp
    core/ShareExporter.cpp
    core/ShareExporter.hpp
    core/ShareSplitter.cpp
    core/ShareSplitter.hpp
    core/LocalSend.cpp
    core/LocalSend.hpp
    core/WebcamRecorder.cpp
    core/WebcamRecorder.hpp
    model/Preset.cpp
    model/Preset.hpp
    model/PresetStore.cpp
    model/PresetStore.hpp
    model/FileNameTemplate.cpp
    model/FileNameTemplate.hpp
    model/RegionStore.cpp
    model/RegionStore.hpp
    platform/IdleMonitor.hpp
    platform/WindowList.hpp
    platform/OsIntegration.hpp
    platform/ProcessLoopback.hpp
    library/AudioCard.cpp
    library/AudioCard.hpp
    library/ClipLibrary.cpp
    library/ClipLibrary.hpp
    library/VideoFolderScanner.cpp
    library/VideoFolderScanner.hpp
    library/ThumbnailCache.cpp
    library/ThumbnailCache.hpp
    ui/MainWindow.cpp
    ui/MainWindow.hpp
    ui/AudioPanel.cpp
    ui/AudioPanel.hpp
    # "PC audio from": the picker beside the PC Audio checkbox.
    ui/PcAudioAppsDialog.cpp
    ui/PcAudioAppsDialog.hpp
    ui/RecentListWidget.hpp
    ui/PresetEditorDialog.cpp
    ui/PresetEditorDialog.hpp
    ui/MousePreview.cpp
    ui/MousePreview.hpp
    ui/StatusBadge.cpp
    ui/StatusBadge.hpp
    ui/CountdownOverlay.cpp
    ui/CountdownOverlay.hpp
    ui/ScreenBorderOverlay.cpp
    ui/ScreenBorderOverlay.hpp
    ui/GuidesOverlay.cpp
    ui/GuidesOverlay.hpp
    ui/RecorderControlsOverlay.cpp
    ui/RecorderControlsOverlay.hpp
    ui/AutoSplitDialog.cpp
    ui/AutoSplitDialog.hpp
    ui/ShareExportDialog.cpp
    ui/ShareExportDialog.hpp
    ui/WebcamPreview.cpp
    ui/WebcamPreview.hpp
    ui/MouseFxOverlay.cpp
    ui/MouseFxOverlay.hpp
    ui/SpotlightPreview.cpp
    ui/SpotlightPreview.hpp
    ui/ZoomPreview.cpp
    ui/ZoomPreview.hpp
    ui/ShortcutConflictDialog.cpp
    ui/ShortcutConflictDialog.hpp
    ui/ClipLibraryWindow.cpp
    ui/ClipLibraryWindow.hpp
    ui/RecordingVideoPicker.cpp
    ui/RecordingVideoPicker.hpp
    ui/MediaFileDetailsDialog.cpp
    ui/MediaFileDetailsDialog.hpp
    ui/WindowScreen.cpp
    ui/WindowScreen.hpp
    ui/PresetDelete.hpp
    ui/CrashReportDialog.cpp
    ui/CrashReportDialog.hpp
    ui/RecordingDelete.cpp
    ui/RecordingDelete.hpp
    ui/SystemSettingsWidget.cpp
    ui/SystemSettingsWidget.hpp
    ui/ExportDoneDialog.cpp
    ui/ExportDoneDialog.hpp
    ui/PhoneSharingDialog.cpp
    ui/PhoneSharingDialog.hpp
    platform/PhoneSharingNative.hpp
    platform/PhoneSharingNativeStub.cpp
    ui/ExportProgressDialog.cpp
    ui/ExportProgressDialog.hpp
    ui/LoadingDialog.cpp
    ui/LoadingDialog.hpp
    ui/ErrorLogsPanel.cpp
    ui/ErrorLogsPanel.hpp
    ui/MainDevPanel.cpp
	ui/UiIcons.cpp
	ui/FuzzyMatch.hpp
	ui/SearchPicker.cpp
	ui/SearchPicker.hpp
	ui/UrlDragList.hpp
	ui/InfoHint.hpp
	ui/MenuHints.hpp
	ui/EditorLog.hpp
	ui/UiIcons.hpp
	ui/UiText.cpp
	ui/UiText.hpp
    ui/MainDevPanel.hpp
    ui/RegionTool.cpp
    ui/RegionDraw.cpp
    ui/NativeWindowOps.cpp
    ui/WindowPicker.cpp
    ui/WindowPicker.hpp
    ui/RegionTool.hpp
    ui/RegionDraw.hpp
    ui/MultiAreaOverlay.cpp
    ui/MultiAreaOverlay.hpp
    ui/AreaStyle.hpp
    ui/RegionDialogs.cpp
    ui/RegionDialogs.hpp
    # Built-in trim / crop / export editor (isolated module).
    editor/BatchExport.cpp
    editor/BatchExport.hpp
    editor/FlowLayout.cpp
    editor/FlowLayout.hpp
    editor/InspectorSection.cpp
    editor/InspectorSection.hpp
    editor/ToolbarLayout.cpp
    editor/ToolbarLayout.hpp
    editor/KeyList.cpp
    editor/KeyList.hpp
    editor/ParamSlider.cpp
    editor/ParamSlider.hpp
    editor/DeleteRouting.hpp
    editor/Filmstrip.hpp
    editor/FrameSeeker.cpp
    editor/HdrToSdr.cpp
    editor/HdrToSdr.hpp
    editor/SwsImage.hpp
    editor/PreviewDecoder.cpp
    editor/PreviewDecoder.hpp
    editor/ProxyMedia.cpp
    editor/ProxyMedia.hpp
    editor/SendToFull.hpp
    editor/StillImage.cpp
    editor/StillImage.hpp
    editor/CanvasFit.hpp
    editor/ExportEstimate.cpp
    editor/ExportEstimate.hpp
    editor/FrameSeeker.hpp
    editor/ClipExporter.cpp
    editor/NumberedCover.hpp
    editor/InspectorTextVariations.cpp
    editor/InspectorTextVariations.hpp
    # Text to speech: the window, the services, the narration's audio and its
    # linked place on the timeline.
    editor/tts/TtsDialog.cpp
    editor/tts/TtsDialog.hpp
    editor/tts/TtsEngine.cpp
    editor/tts/TtsEngine.hpp
    editor/tts/TtsText.hpp
    editor/tts/TtsMarkup.hpp
    editor/tts/TtsPlan.hpp
    editor/tts/TtsSynthesizer.cpp
    editor/tts/TtsSynthesizer.hpp
    editor/tts/TtsProviders.hpp
    editor/tts/TtsAudio.hpp
    editor/tts/SpeechPlacement.hpp
    # The cover picture inside each exported MP4/MOV.
    editor/CoverArt.cpp
    editor/CoverArt.hpp
    editor/ClipExporter.hpp
    editor/GifEncoder.cpp
    editor/GifEncoder.hpp
    editor/EditorWidgets.cpp
    editor/EditorWidgets.hpp
    editor/GripCursor.hpp
    editor/TrackEditor.cpp
    editor/TrackEditor.hpp
    editor/ShortcutRegistry.cpp
    editor/ShortcutRegistry.hpp
    editor/ShortcutPanel.cpp
    editor/ShortcutPanel.hpp
    editor/DevPanel.cpp
    editor/DevPanel.hpp
    editor/AudioExtract.cpp
    editor/AudioExtract.hpp
    editor/AudioExtractDialog.cpp
    editor/AudioExtractDialog.hpp
    editor/AudioRecorder.cpp
    editor/AudioRecorder.hpp
    # Slip, in a window of its own: one clip, its preview, its source's strip.
    editor/SlipDialog.cpp
    editor/SlipDialog.hpp
    editor/RandomClipCompareDialog.cpp
    editor/RandomClipCompareDialog.hpp
    editor/SystemAudioCapture.cpp
    editor/SystemAudioCapture.hpp
    editor/WavSilence.cpp
    editor/WavSilence.hpp
    editor/SilenceTrim.cpp
    editor/SilenceTrim.hpp
    editor/SilenceTrimDialog.cpp
    editor/SilenceTrimDialog.hpp
    editor/BeatDetector.cpp
    editor/BeatDetector.hpp
    editor/BeatAudio.cpp
    editor/BeatDetectionDialog.cpp
    editor/BeatDetectionDialog.hpp
    editor/SocialSafeAreas.hpp
    editor/LevelMeter.cpp
    editor/LevelMeter.hpp
    editor/VoiceoverTrack.cpp
    editor/VoiceoverTrack.hpp
    editor/VoiceoverMixer.cpp
    editor/VoiceoverMixer.hpp
    editor/SceneDetector.cpp
    editor/SceneDetector.hpp
    editor/SceneSplitDialog.cpp
    editor/SceneSplitDialog.hpp
    editor/EditorColors.hpp
    editor/FadeCurve.hpp
    editor/AudioPreview.cpp
    editor/AudioPreview.hpp
    editor/TimelineAudio.cpp
    editor/TimelineAudio.hpp
    editor/TimelineOverview.cpp
    editor/TimelineOverview.hpp
    editor/TimelineThumbs.cpp
    editor/TimelineThumbs.hpp
    editor/AudioRetimer.cpp
    editor/AudioRetimer.hpp
    editor/ExportOptionsDialog.cpp
    editor/ProjectPresetDialog.cpp
    editor/ProjectPresetDialog.hpp
    editor/ProjectPresets.cpp
    editor/ProjectPresets.hpp
    editor/ExportOptionsDialog.hpp
    editor/VideoEditorWindow.cpp
    editor/VideoEditorWindow.hpp
    editor/EditorDialogScope.hpp
    editor/EditorFileDialog.hpp
    editor/LoadingTask.hpp
    editor/ClipboardPaste.cpp
    editor/ClipboardPaste.hpp
    editor/LinkDownload.cpp
    editor/LinkDownload.hpp
    # Component runtime: every clip feature is a component, built-in or scripted.
    editor/component/Component.cpp
    editor/component/Component.hpp
    editor/component/ComponentRegistry.cpp
    editor/component/ComponentRegistry.hpp
    editor/component/ComponentStack.cpp
    editor/component/ComponentStack.hpp
    editor/component/ComponentEnvelope.hpp
    editor/component/ComponentJson.hpp
    editor/component/ComponentPresets.hpp
    editor/component/ComponentPresetClip.hpp
    editor/component/ComponentPanel.cpp
    editor/component/ComponentPanel.hpp
    editor/component/ScriptComponent.cpp
    editor/EditConsole.cpp
    editor/EditConsole.hpp
    editor/component/TextSubtitle.hpp
    editor/subtitles/Transcript.hpp
    editor/subtitles/AudioForSpeech.cpp
    editor/subtitles/AudioForSpeech.hpp
    editor/subtitles/SpeechTranscriber.cpp
    editor/subtitles/SpeechProviders.hpp
    editor/subtitles/SpeechTranscriber.hpp
    editor/subtitles/SecretStore.cpp
    editor/subtitles/SecretStore.hpp
    editor/subtitles/SubtitleDialog.cpp
    editor/subtitles/SubtitleDialog.hpp
    editor/component/ShaderComponent.cpp
    editor/timeline/ZoomKeyframes.cpp
    editor/timeline/ZoomKeyframes.hpp
    ui/MonitorMatch.cpp
    ui/MonitorMatch.hpp
    ui/SingleInstance.cpp
    ui/SingleInstance.hpp
    ui/StartupSplash.cpp
    ui/StartupSplash.hpp
    ui/WheelGuard.cpp
    editor/component/TransformScriptComponent.cpp
    editor/component/ScriptComponent.hpp
    editor/component/BuiltinComponents.cpp
    editor/component/BuiltinComponents.hpp
    # User-authored GLSL post-processing shaders (preview + baked into export).
    editor/shader/ShaderEffect.hpp
    editor/shader/SpotlightGl.cpp
    editor/shader/SpotlightGl.hpp
    editor/shader/ShaderRenderer.cpp
    editor/shader/GpuFx.hpp
    editor/shader/GpuFxGl.cpp
    editor/shader/GpuFxGl.hpp
    editor/shader/ShaderRenderer.hpp
    # "Full editing" multi-track NLE timeline.
    editor/timeline/TimelineModel.hpp
    editor/timeline/SeparateClips.hpp
    editor/timeline/Spark.hpp
    editor/timeline/SparkLimits.hpp
    editor/timeline/TextStylePresets.hpp
    editor/timeline/TextVariations.hpp
    editor/timeline/ClipVariations.hpp
    editor/timeline/RichText.hpp
    editor/timeline/PathCurve.hpp
    editor/timeline/VariationPresets.hpp
    editor/timeline/TimelineView.cpp
    editor/timeline/SceneSplit.hpp
    editor/timeline/PastePlacement.hpp
    editor/timeline/SoundRules.cpp
    editor/timeline/SoundRules.hpp
    editor/timeline/SoundLibrary.cpp
    editor/timeline/SoundLibrary.hpp
    editor/timeline/SoundPresets.cpp
    editor/timeline/SoundPresets.hpp
    editor/component/SlideMotion.hpp
    editor/timeline/TimelineView.hpp
    editor/timeline/Ease.hpp
    editor/timeline/Transitions.cpp
    editor/timeline/Transitions.hpp
    editor/timeline/EffectClip.cpp
    editor/timeline/EffectClip.hpp
    editor/timeline/Spotlight.cpp
    editor/timeline/Spotlight.hpp
    editor/timeline/KeyframeEditor.cpp
    editor/timeline/KeyframeEditor.hpp
    editor/timeline/TimelineCompositor.cpp
    editor/timeline/TimelineCompositor.hpp
    # Colour emoji in text clips (the pack is copied next to the exe below).
    editor/timeline/Emoji.cpp
    editor/timeline/Emoji.hpp
    editor/timeline/TextStyleJson.hpp
    editor/timeline/TimelineJson.hpp
    # Per-clip transform scripting (QJSEngine).
    editor/script/TransformScript.cpp
    editor/script/TransformScript.hpp
)

if(ENABLE_HARPIA_XA1)
  target_compile_definitions(harpia-recorder PRIVATE HARPIA_HAVE_XA1=1)
  target_sources(
    harpia-recorder
    PRIVATE
      editor/audio_lib_remote_server/AudioLibRemoteServer.cpp
      editor/audio_lib_remote_server/AudioLibRemoteServer.hpp
      editor/audio_lib_remote_server/AudioLibRemoteServerBrowser.cpp
      editor/audio_lib_remote_server/AudioLibRemoteServerBrowser.hpp
      editor/audio_lib_remote_server/AudioLibRemoteServerPreview.cpp
      editor/audio_lib_remote_server/AudioLibRemoteServerPreview.hpp
      editor/audio_lib_remote_server/AudioLibRemoteServerSound.hpp
  )
  if(OS_WINDOWS)
    target_sources(
      harpia-recorder
      PRIVATE
        editor/audio_lib_remote_server/AudioLibRemoteServerWindowsTrust.cpp
        editor/audio_lib_remote_server/AudioLibRemoteServerWindowsTrust.hpp
    )
  endif()
endif()

if(ENABLE_HARPIA_YTDLP)
  target_compile_definitions(harpia-recorder PRIVATE HARPIA_HAVE_YTDLP=1)
  target_sources(
    harpia-recorder
    PRIVATE
      editor/ytdlp/YtDlp.cpp
      editor/ytdlp/YtDlp.hpp
      editor/ytdlp/YtDlpSettingsWidget.cpp
      editor/ytdlp/YtDlpSettingsWidget.hpp
      editor/ytdlp/UrlDownloadDialog.cpp
      editor/ytdlp/UrlDownloadDialog.hpp
  )
endif()

# Platform-specific idle detection + foreground-window backends.
if(OS_WINDOWS)
  target_sources(harpia-recorder PRIVATE
    platform/win/WinIdleMonitor.cpp
    platform/win/WinForegroundWatcher.cpp
    platform/win/WinWindowList.cpp
    platform/win/WinCameraAccess.cpp
    # One app's sound, or all but one app's: the recorder's PC audio choice and
    # the voiceover panel's Windows audio.
    platform/win/WinProcessLoopback.cpp
    # Taskbar id, out of power throttling, the graphics-card choice.
    platform/win/WinOsIntegration.cpp
    # Compiled into the .exe: the icon, and the name and version Windows shows
    # for it ("Harpia Recorder and Editor" in Task Manager and Properties).
    resources/harpia.rc
    # Merged into the .exe's manifest: Windows 10/11, long paths.
    resources/harpia.manifest)
  # The resource script's version numbers, from Version.hpp, written at build
  # time so a patch bump needs no re-configure (rc.exe cannot read Version.hpp).
  set(_harpia_rc_gen "${CMAKE_CURRENT_BINARY_DIR}/generated")
  add_custom_command(
    OUTPUT "${_harpia_rc_gen}/harpia_version_rc.h"
    COMMAND "${CMAKE_COMMAND}" -DVERSION_HPP=${CMAKE_CURRENT_SOURCE_DIR}/Version.hpp
            -DOUT=${_harpia_rc_gen}/harpia_version_rc.h -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/harpia-rc-version.cmake
    DEPENDS Version.hpp cmake/HarpiaVersion.cmake cmake/harpia-rc-version.cmake
    COMMENT "Harpia version for the Windows resources"
    VERBATIM)
  target_sources(harpia-recorder PRIVATE "${_harpia_rc_gen}/harpia_version_rc.h")
  target_include_directories(harpia-recorder PRIVATE "${_harpia_rc_gen}")
  # DPAPI (CryptProtectData) seals the transcription API key -- SecretStore.cpp.
  # dbghelp: the stack and the minidump in a crash report -- CrashGuard.cpp.
  # shell32: the taskbar id (SetCurrentProcessExplicitAppUserModelID).
  # ole32 + version: recording Windows audio (the voiceover panel, the PC audio
  # app choice) -- COM for WASAPI, and an app's own name ("Google Chrome") from
  # its version resource.
  target_link_libraries(harpia-recorder PRIVATE crypt32 dbghelp dwmapi shell32 ole32 version)
elseif(OS_LINUX OR OS_FREEBSD OR OS_OPENBSD)
  target_sources(harpia-recorder PRIVATE
    platform/nix/NixIdleMonitor.cpp
    platform/nix/NixForegroundWatcher.cpp
    platform/nix/NixWindowList.cpp
    platform/nix/NixCameraAccess.cpp
    platform/OsIntegrationStub.cpp)
  # Wayland/GNOME idle uses the Mutter IdleMonitor over D-Bus (Qt::DBus); X11/Xss
  # are loaded at runtime via dlopen, so only libdl is needed at link time.
  find_package(Qt6 REQUIRED DBus)
  target_link_libraries(harpia-recorder PRIVATE Qt::DBus ${CMAKE_DL_LIBS})
elseif(OS_MACOS)
  enable_language(OBJCXX)
  target_sources(harpia-recorder PRIVATE
    platform/mac/MacIdleMonitor.cpp
    platform/mac/MacForegroundWatcher.cpp
    platform/mac/MacWindowList.cpp
    platform/mac/MacCameraAccess.cpp
    platform/mac/MacCapture.hpp
    platform/mac/MacCapture.mm
    platform/mac/MacPhoneSharing.mm
    platform/OsIntegrationStub.cpp)
  set_source_files_properties(
    platform/mac/MacCapture.mm platform/mac/MacPhoneSharing.mm
    PROPERTIES COMPILE_OPTIONS "-fobjc-arc"
  )
  target_link_libraries(
    harpia-recorder PRIVATE "-framework AVFoundation" "-framework CoreGraphics" "-framework Cocoa"
  )
endif()

if(OS_WINDOWS)
  include(cmake/os-windows.cmake)
elseif(NOT OS_MACOS)
  # Google's Noto emoji, drawn in text clips (editor/timeline/Emoji.hpp), next
  # to the program. Windows copies them into the rundir (cmake/os-windows.cmake).
  add_custom_command(
    TARGET harpia-recorder
    POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/resources/emoji/noto-emoji.pack"
            "$<TARGET_FILE_DIR:harpia-recorder>"
    VERBATIM
  )
endif()

set_target_properties_obs(
  harpia-recorder
  PROPERTIES FOLDER harpia OUTPUT_NAME "$<IF:$<PLATFORM_ID:Windows>,harpia,harpia-recorder>"
)

# Graphics modules, capture/encoder plugins and recording helpers are loaded
# at runtime; linking libobs does not make a targeted build include them.
include(cmake/HarpiaRuntimeTargets.cmake)
harpia_add_runtime_dependencies(harpia-recorder)

if(OS_MACOS)
  include(cmake/os-macos.cmake)
endif()
