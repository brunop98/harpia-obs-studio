# macOS readiness

The original source audit was run on 2026-10-24 against commit `2613c8fbc`.
The recording and bundle changes below still need a native Mac build and a
recording test with real displays and audio devices.

## Recording and packaging

- `cmake --build --preset macos` assembles
  `build_macos/rundir/RelWithDebInfo/Harpia.app`. It embeds the Cocoa renderer,
  both macOS capture plugins, OBS effects, Qt and FFmpeg dependencies, and the
  muxing helper. Assembly checks the bundle's Mach-O library paths before
  signing it and publishing it. See [build instructions](README.md#building-on-macos).
- Monitor selection uses each Qt screen's native display UUID and passes it to
  ScreenCaptureKit with the cursor setting. The recorder waits for a captured
  frame before writing a file and saves the take if the capture stream stops.
  The ScreenCaptureKit video and audio properties callbacks also handle static
  queries with no source instance.
- Harpia requests Screen Recording access when recording requires it and uses
  the native microphone and camera prompts when the preset enables those
  devices. The bundle has permission usage descriptions and a stable app ID.
- PC Audio on macOS captures the system mix through ScreenCaptureKit. The
  video source leaves audio to the dedicated source so it is included once.
  Microphone input stays on CoreAudio. Per-app audio remains a Windows feature.

## Reliability and feature parity

| Area | Evidence/status | Work needed |
| --- | --- | --- |
| Recording controls in output | [Controls](ui/RecorderControlsOverlay.cpp#L280) and [region frames](ui/RegionTool.cpp#L73) use Windows-only capture exclusion. Mac capture excludes no windows by default. | Add selective ScreenCaptureKit exclusions. Preserve intended mouse effects: excluding all Harpia windows would also remove the mouse-effect overlay. |
| Retina and multiple displays | [Native display mapping](platform/mac/MacCapture.mm) pairs each Qt screen with its display UUID. | Test mixed scaling, negative coordinates, rearrangement, hot-plug and region cropping in physical pixels. |
| Window picking/capture/follow | [MacWindowList](platform/mac/MacWindowList.cpp#L10) is a stub; [native window capture selection](core/CaptureManager.cpp#L31) returns null on Mac. | Implement native window enumeration/identity and OBS/SCK source settings, or explicitly disable unsupported modes. |
| Focus auto-pause | [MacForegroundWatcher](platform/mac/MacForegroundWatcher.cpp#L5) returns no process. | Implement foreground app tracking, stable app identity and pause/resume handling. |
| Global recording shortcuts | [GlobalHotkeys](core/GlobalHotkeys.cpp#L110) falls back to focused-window shortcuts outside Windows. | Add a Mac global-hotkey backend, conflict handling and native key labels; test F-key/system shortcut conflicts. |
| Click ripples | [MouseFxOverlay](ui/MouseFxOverlay.cpp#L95) detects mouse buttons only on Windows. | Implement global Mac click events with the appropriate permission behavior, or hide this option. |
| Hardware recording encoder | [EncoderFactory](core/EncoderFactory.cpp#L25) lists NVENC/AMF/QSV/VAAPI, not Apple VideoToolbox; [plugin selection](../plugins/CMakeLists.txt#L46) has no Apple encoder plugin. | Add VideoToolbox integration and encoder-specific quality controls. Current fallback is software H.264; HEVC has no software fallback. Measure 1080p/4K throughput, battery use and heat. |
| Editor/export GPU resources | [ShaderRenderer](editor/shader/ShaderRenderer.cpp#L143), [GpuFxGl](editor/shader/GpuFxGl.cpp#L234) and [SpotlightGl](editor/shader/SpotlightGl.cpp#L185) create offscreen surfaces on their calling thread, including export workers. | Follow Qt's GUI-thread creation/destruction requirement for window-backed offscreen surfaces while keeping rendering contexts on their worker. Reproduce and verify on Mac; no Mac crash was reproduced in this audit. |
| Custom shader failure | [ShaderComponent](editor/component/ShaderComponent.cpp#L107) passes the frame through when rendering fails. | Report unavailable custom effects clearly; verify preview/export parity. Built-in effects have CPU fallbacks. |
| API-key storage | [SecretStore](editor/subtitles/SecretStore.cpp#L23) uses reversible XOR/base64 outside Windows. | Add macOS Keychain storage and migrate existing saved keys. |
| URL-download helpers | [YtDlp](editor/ytdlp/YtDlp.cpp#L343) searches an override or PATH. Finder launch may lack Homebrew tool paths. | Deploy architecture-matched helpers or discover explicit paths for yt-dlp, FFmpeg CLI and required JavaScript runtimes. Test from Finder without a shell environment. Keep cookie-file fallback and add Mac-specific cookie/Keychain error guidance. |
| Media moved from Windows | [Project saving](editor/VideoEditorWindow.cpp#L12957) retains native source paths. Manual relinking already exists. | Test Windows-to-Mac relinking and consider portable relative references/media collection. Verify fonts and caption layout across machines. |
| Audio-device compatibility | [AudioPreview](editor/AudioPreview.cpp#L98) can silently decline devices without float stereo 48 kHz support. | Test built-in, Bluetooth and USB devices, reconnect/default-device changes and format conversion; expose failures and use a supported-format fallback where needed. |

OpenGL deprecation alone does not establish that the application needs a Metal
rewrite before its first functional Mac release. The repository has a Mac
OpenGL backend and transitive OpenGL linkage. Validate graphics-context creation,
effects, export and performance on real target Macs, then decide whether a Metal
migration is necessary for the supported OS versions and performance goals.

## Build policy and validation

- Harpia targets macOS 13 and later. The pinned Qt Core framework requires
  macOS 13. Building uses the Xcode generator and the macOS 26.5 SDK or newer.
  The SDK requirement is separate from the runtime minimum.
- Start with a native-architecture build. The dependency archives are
  universal, and the application follows the requested Xcode architecture.
  Validate each architecture you plan to distribute.
- Confirm the available FFmpeg codecs in the assembled app. H.264 via x264 is
  the baseline for recording. Editor and share formats have additional codec
  and filter requirements.

Add native macOS build/package CI and a portable test runner. The existing
[A/V runner](tests/run_avsync.sh#L177) uses `nproc` and GNU linker group flags
that stock macOS does not support. Both runners also have Linux-specific `moc`
fallback paths. CMake/CTest targets would allow consistent Qt discovery,
compiler selection and linking. Headless unit checks should be supplemented by
real Cocoa, graphics, permission and audio tests.

Release acceptance should include:

1. Finder launch from a downloaded, signed/notarized app on a clean Mac;
   plugins, engine effects, Qt plugins, emoji and mux helper are found.
2. First-run permission grant, refusal, regrant and revocation; useful errors
   instead of blank captures or silent audio.
3. Full-display and region recording on built-in Retina and external monitors;
   cursor visibility, display switching, resize/hot-plug and overlay exclusion.
4. Microphone, system and per-app audio, separate tracks and sustained A/V sync;
   headphones/Bluetooth/USB device changes.
5. MP4 recording with pause/resume and interruption recovery; hardware encoding
   performance, file size, CPU load, heat and memory over a sustained session.
6. Project/media loading, multi-clip editing, images, audio, keyframes, captions,
   text styles and preview/export parity, including GPU/custom effects.
7. Export/cancel/failure cleanup for MP4/WebM/GIF, batch export and Discord
   49 MB parts; verify actual codecs and durations.
8. Recent projects, relinking Windows-created projects, downloaded URL media,
   helper discovery, native shortcuts, Finder reveal and Trash.

Existing pieces to retain include Mac idle detection, the CoreAudio microphone
and AVCapture webcam source IDs, Qt/FFmpeg editor logic, writable
`QStandardPaths` locations, native Finder reveal and Qt Trash support. Qt's
standard shortcuts and `ControlModifier` already map to Command appropriately
on macOS; hard-coded `Ctrl+...` explanatory text still needs native labels.
