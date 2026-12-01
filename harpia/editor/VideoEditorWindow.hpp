#pragma once

#include "BatchExport.hpp"  // BatchExporter::Item, ClipExporter::Options
#include "ClipExporter.hpp" // Options, for the batch export signature

#include "TrackEditor.hpp"        // CutSegment (stored in EditorSnapshot)
#include "VoiceoverTrack.hpp"     // VoiceoverClip (stored in EditorSnapshot)
#include "shader/ShaderEffect.hpp"    // ShaderState / ShaderParam (post-processing)
#include "timeline/TimelineModel.hpp"  // TlClip / TlTransform (Full-editing timeline)
#include "timeline/ZoomKeyframes.hpp"  // ZoomSettings (the "Zoom here" shape)
#include "SendToFull.hpp"             // clipsFromSegments / clipsFromTrim
#include "DevPanel.hpp"                 // EditorChromeParams / EditorInspectorParams
#include "component/ComponentPanel.hpp"  // ComponentPanel::View (Inspector model)
#include "timeline/TimelineView.hpp"    // ClipboardEntry (timeline copy/paste)
#include "timeline/SoundRules.hpp"      // SoundInfo (sounds for events)
#include "subtitles/Transcript.hpp"     // GroupRule / SubtitleLook (text to speech)

#include <QCache>
#include <QDateTime>
#include <QDialog>
#include <QElapsedTimer>
#include <QPointer>
#include <QImage>
#include <QList>
#include <QRect>
#include <QString>
#include <QStringList>
#include <QVector>

#include <atomic>
#include <functional>
#include <QSet>

#include <memory>
#include <optional>
#include <thread>
#include <vector>

class QButtonGroup;
class QMenu;
class QStringListModel;
class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QFormLayout;
class QLabel;
class QListWidget;
class QListWidgetItem;
class QProgressDialog;
class QUrl;
class QPushButton;
class QToolButton;
class QSlider;
class QTabWidget;
class QSplitter;
class QSpacerItem;
class QStackedWidget;
class QTimer;
class QFileSystemWatcher;
class QSpinBox;
class QPlainTextEdit;
class QFontComboBox;
class QLineEdit;
class QDragEnterEvent;
class QDropEvent;
class QEvent;
class QAction;
class QMenuBar;
class QVBoxLayout;
class QShowEvent;
class QKeyEvent;
namespace harpia {
class InspectorSection;
class ToolbarLayout;
class SubtitleDialog;
#ifdef HARPIA_HAVE_YTDLP
class UrlDownloadDialog;
#endif
class LinkDownload;
class PreviewRenderWarning;
}
class QResizeEvent;
class QJsonObject;

namespace harpia {

class PreviewDecoder;
class TimelineOverview;
class ProxyBuilder;
class ExportProgressDialog;
class LoadingDialog;
struct TtsResult;

// A full snapshot of the editor's undoable state. Undo/redo restores one of
// these; snapshot-based history is simple and robust for this size of state.
struct EditorSnapshot {
	QVector<CutSegment> segments;
	qint64 trimStart = 0;
	qint64 trimEnd = 0;
	double speed = 1.0;
	bool cropEnabled = false;
	QRect cropRect;
	QVector<VoiceoverClip> voiceClips;
	QSize projectCanvas;
	double projectFps = 0.0;
	int originalVolume = 100;
	bool duckOriginal = false;
	TimelineModel timeline;       // "Full editing" multi-track timeline
	// What was selected on that timeline: undo brings the selection back with
	// the edit, and a change of selection is a step of its own.
	TlSelection selection;

	// Everything but the selection.
	bool sameContent(const EditorSnapshot &o) const
	{
		return segments == o.segments && trimStart == o.trimStart && trimEnd == o.trimEnd &&
		       speed == o.speed && cropEnabled == o.cropEnabled && cropRect == o.cropRect &&
		       voiceClips == o.voiceClips && projectCanvas == o.projectCanvas && projectFps == o.projectFps &&
		       originalVolume == o.originalVolume && duckOriginal == o.duckOriginal && timeline == o.timeline;
	}
	bool operator==(const EditorSnapshot &o) const { return sameContent(o) && selection == o.selection; }
};

class AudioRecorder;
class DevPanel;
struct ProjectPreset;
struct SoundRef;
class FrameSeeker;
class LevelMeter;
class PreviewCanvas;
class VoiceoverTrack;
class Timeline;
class TrackEditor;
class TimelineThumbs;
class ClipExporter;
class BatchExporter;
class ThumbnailCache;
class ShaderRenderer;
class TimelineView;
class KeyframeEditor;
class ShortcutRegistry;
class ShortcutPanel;
class TransformEvaluator;
class KeyList;
class ParamSlider;
class AudioPreview;
#ifdef HARPIA_HAVE_XA1
class AudioLibRemoteServerBrowser;
#endif

// One video the editor can cut from. The first source is the file the editor
// was launched on; more are added via the sidebar / drag-and-drop. Each owns
// its own decoder and background filmstrip so switching the active source is
// instant and cuts from any source preview/play correctly.
struct EditorSource {
	int id = 0; // stable, monotonic
	QString path;
	// The file the USER picked, when `path` is not it.
	//
	// An audio-only source is decoded to a session WAV and that decode becomes
	// `path` -- everything downstream reads one uniform format. But the session
	// WAV lives in a temp folder that is gone by the next run, so a project
	// that saved it saved a path that can never be found again. This is what
	// gets written to the project and reopened from it.
	QString origPath;
	// A Sound Library slot ("Whoosh") when the source IS that slot: saved in
	// the project, and on open, or when the library changes, the source is
	// re-pointed at whatever file the slot plays now.
	QString librarySlot;
	QString name;
	qint64 durationMs = 0;
	int width = 0;
	int height = 0;
	double fps = 0.0; // original video rate, retained when media is unavailable
	bool missing = false; // project reference retained without a decoded source
	std::unique_ptr<FrameSeeker> seeker;
	TimelineThumbs *thumbs = nullptr; // parented to the window
	QVector<QImage> thumbCache;       // last emitted filmstrip
};

// A lightweight built-in video editor with two modes:
//  - Simple Trim: one start/end range on a timeline (with live frame preview
//    under the handles), a single playback speed, optional crop.
//  - Multi-Cut: drag on a Source track to select sections to keep; each cut
//    becomes a segment on an Output track (reorder by dragging, delete, and a
//    per-cut playback speed via the speed slider). Play previews the assembled
//    output; export concatenates the cuts (audio pitch-corrected per speed).
// Exports to a new file (MP4/GIF/MKV/MOV/WebM) — the original is never
// modified. Emits exported() with the new file's path so the owner can refresh
// the Clips Library.
class VideoEditorWindow : public QDialog {
	Q_OBJECT
public:
	// libraryFolders: the app's recording output folders, so the Sources panel's
	// "Library" tab can offer existing recordings to add as sources.
	// An EMPTY inPath opens the editor blank: no source, no clips, and a panel
	// over the preview offering "Add video" and "Load project". The first video
	// added then becomes the launch file in every sense -- the canvas size, the
	// frame rate and the export defaults all come from it, exactly as they
	// would have if the editor had been opened on that file to begin with.
	explicit VideoEditorWindow(const QString &inPath, const QStringList &libraryFolders = {},
				   QWidget *parent = nullptr);
	~VideoEditorWindow() override;

	bool isValid() const { return valid_; }

	// Is any editor window open right now? A counter rather than a flag on the
	// owner: the editor is opened from two places (the recent strip and the
	// Clip Library), and the recorder window needs the answer without either of
	// them having to tell it.
	static bool anyOpen() { return openCount_ > 0; }
	// Ask every independent editor to close before the recorder/application
	// shuts down. Cancel, or an editor's active modal task, keeps it running.
	static bool closeAllWindows();

	// The project's output format, after resolving "Auto" against the first
	// source. Everything that renders or encodes goes through these two, so the
	// preview and the export can never disagree about the canvas or the rate.
	QSize previewCanvasSize();
	QSize timelineCanvasSize() const;
	// Multi-Cut's output resolution: the primary source, which is what the
	// multi-source export encodes to. Public for the same reason as above --
	// the preview and the export have to agree, so it is one answer.
	QSize multiCutCanvasSize() const;
	double timelineFps() const;

	// Save to / open from an explicit path, with no dialog. The menu items wrap
	// these; tests and the autosave timer use them directly.
	// Reading a still, and what the dialog may offer. Both are pure functions of
	// their input with no window state, and both are public because the failure
	// path is the interesting one and a test has to be able to reach it.
	//
	// readStillImage tries Qt first and falls back to libav for the formats this
	// Qt build has no plugin for (WebP, most often). Null on failure, with *why
	// naming which stage failed and what this build can actually read.
	static QImage readStillImage(const QString &path, QString *why);
	static QString imageOpenFilter();

	// Where a source's media actually lives, and whatever the info line last
	// said. Both are here for tests: a paste is only correct if it left a FILE
	// behind, and the "nothing usable on the clipboard" message is a feature
	// rather than a log line, so both have to be observable.
	QString sourcePathForTest(int sourceId) const;
	// The file the user chose for a source -- for audio, the original rather
	// than the session's decoded copy -- i.e. what a saved project points at.
	QString sourceFileForTest(int sourceId) const;
	QString infoTextForTest() const;
	int activeSourceIdForTest() const { return activeSourceId_; }

	// The Animation section's keyframe list: what its right-click menu and its
	// drag-to-reorder do to the selected clip, one undo step each. Public so a
	// test can drive the same calls as the menu without opening it. Reordering
	// moves the POSES; the key times stay put (reorderKeyPoses).
	enum class KeyRowAction { MoveFirst, MoveLast, Reset, Delete };
	void keyRowAction(int row, KeyRowAction act);
	void applyKeyRowOrder(const QVector<int> &order, int landed);
	void keyRowMenu(int row, const QPoint &globalPos);

	QString saveProjectTo(const QString &path, bool quiet);
	bool openProjectAt(const QString &path);

	// Text to speech: a finished narration (a WAV) and the times of its words,
	// put at the playhead as an audio clip and caption clips LINKED
	// (TlClip::link), so moving one moves all. One undo step. The Text to
	// speech window calls it; public so a test can too, without a network.
	void addSpeechClips(const QString &wavPath, qint64 durationMs, const QVector<ClipWordTime> &words,
			    const GroupRule &rule, const SubtitleLook &look, const QString &specJson = QString(),
			    qint64 atMs = -1);

	// Re-speaking one sentence of a narration (right-click a caption): the
	// sentence under (track, clip) -- at atOutMs when that is the narration's
	// audio -- as its captions say it now, and the narration's link id.
	// Empty, with *why, when there is none.
	QString narrationSentenceAt(int track, int clip, qint64 atOutMs, int *link, QString *why) const;
	// Make a new take of it (the service, the key and the voice the narration
	// was made with); applyRespoken() follows when it arrives.
	void respeakSentence(int track, int clip, qint64 atOutMs);
	// Slip... from a clip's menu: the Slip window for it, applied on OK.
	void openSlip(int track, int clip);
	void openAutoSplit(int track, int clip);
	// The new take in place of the old: the narration's audio spliced (a new
	// file beside the old one), the sentence's captions rebuilt in their own
	// style, everything after it in the narration moved by the difference.
	// One undo step. Public so a test can hand it a take without a network.
	bool applyRespoken(int link, const QString &sentence, const QString &takeWav,
			   const QVector<ClipWordTime> &takeWords, QString *why);

	// Called for every close path (title-bar X, Close button, Esc when not full
	// screen). When there are unsaved edits, asks: Cancel (keep editing) or
	// Close window (discard).
	void reject() override;

	// The editor opens full screen. F11 toggles; leaving lands on a maximised
	// window rather than the small restore size.
	void setFullScreen(bool on);

protected:
	// Drag-and-drop video files onto the editor to add them as sources.
	void dragEnterEvent(QDragEnterEvent *e) override;
	void dropEvent(QDropEvent *e) override;
	void showEvent(QShowEvent *e) override;              // first show: go full screen for real
	void resizeEvent(QResizeEvent *e) override;          // first real size: fix the split
	void keyPressEvent(QKeyEvent *e) override;           // Esc leaves full screen before it closes
	bool eventFilter(QObject *watched, QEvent *e) override; // sync toggle when panel closed

signals:
	void exported(const QString &path);
	void recordingsDeleted(const QStringList &paths);

private slots:
	// The Ctrl+V dispatcher. Ctrl+V has two plausible meanings -- the clips you
	// copied inside Harpia, and the picture you copied outside it -- and one key
	// has to pick; whichever was copied LAST wins. A counter rather than a
	// timestamp, because two copies inside one millisecond are not hypothetical.
	//
	// A slot so a test can reach it the way the shortcut does, rather than
	// through a second code path that might not match.
	void pasteFromClipboard();
	// Add > Paste, as the menu entry does it.
	void pasteSystemClipboardForTest() { pasteSystemClipboard(timelinePlayheadMs()); }
	void copySelectedClipsForTest() { copySelectedClips(false); }
	void onScrub(qint64 ms);
	void onHoverScrub(qint64 ms); // hover preview — never interrupts playback
	// Hovering ended: put the preview back on the marker, in whatever mode.
	// A slot so a test can reach it the way a mouse leaving the widget does.
	void showPlayheadFrame();
	void onPreviewTick();
	void onCropToggled(bool on);
	// Delete/Backspace: remove whatever is selected, in whatever mode.
	void deleteSelection();
	void onSave();
	// "Export this clip…" from the timeline's right-click menu: the same Export
	// window, opened with the sub-range pre-selected.
	void onExportRangeRequested(qint64 fromMs, qint64 toMs);
	void onExportClipsSeparatelyRequested();
	void onExportProgress(int pct, qint64 etaMs, qint64 bytes);
	// Batch export (each Multi-Cut cut to its own file; see BatchExport.hpp).
	void startBatchExport(const ClipExporter::Options &base, const QVector<int> &selection,
			      const QString &prefix, const QString &baseFolder, bool openFolder);
	void onBatchProgress(int index, int count, int overallPct, qint64 etaMs);
	void onBatchFinished(int okCount, int failCount, bool canceled);
	// Run any list of batch items (cuts or text-variation versions).
	void startBatchItems(const ClipExporter::Options &base, const QVector<BatchExporter::Item> &items,
			     const QString &prefix, const QString &baseFolder, bool openFolder);
	// A one-clip batch (the first second, MP4) into `folder`: a test's way into
	// the batch progress and finish above, which the user reaches through the
	// Export window.
	void startBatchForTest(const QString &folder);

private:
	BatchExporter *batch_ = nullptr;
	ExportProgressDialog *batchProgress_ = nullptr;
	bool batchOpenFolder_ = false;
	int batchTotal_ = 0;

private slots:
	void onExportFinished(bool ok, bool canceled, const QString &err);
	void openSilenceTrim();
	void openBeatDetection(int track, int clip);
	void onPlayPause();
	void onResetMarker(); // move the playhead back to the start
	void onPlayTick();
	void undo();
	void redo();
	void onSpeedChanged(int sliderValue); // slider moved (exponential mapping)
	void onSpeedSpinChanged(double value); // typed into the speed box
	void onSegmentsChanged();
	void onSegmentSelected(int index);
	void onVoiceoverRecordClicked();
	void onImportAudioClicked();
	void onAutoCut(); // source-track "Auto-cut on scene changes"
	void onSaveProject();
	void onOpenProject();
	void onAddSource();          // "Add video…" button / sidebar
	void onSourceRowChanged();   // sidebar selection → setActiveSource
	void onSourceDoubleClicked(QListWidgetItem *item); // append whole clip as a cut
	void onRemoveSource();       // remove the selected source (if unused)
	void openRecordingLibrary(); // Add > Add from Library (Full editing only)
#ifdef HARPIA_HAVE_XA1
	void openRemoteAudio();
#endif
	void refreshLibrary();       // rescan the library folders into the Library tab
	void onLibraryDoubleClicked(QListWidgetItem *item); // add a library clip as a source
	void onThumbReady(const QString &path);             // library thumbnail decoded

private:
	// Show only the rows that apply: the background box's colour, opacity,
	// padding and corner radius are meaningless while the box is switched off.
	void syncTextBoxRows();
	// Pick one of the caption's colours with the canvas following the picker.
	// `field` names which colour, so the three text colours share one path.
	//
	// Plain methods, NOT slots: moc parses everything in a slots section, and it
	// reads the pointer-to-member parameter below as a bare QColor -- which
	// compiles into a call that cannot exist. Neither is connected to anything,
	// so neither needs to be a slot.
	void pickTextColor(const QString &title, QColor TlText::*field);

	// Apply a speed value (multi-cut: to the selection; trim: global) and refresh
	// the count label. Callers keep the slider + spin box in sync.
	void applySpeed(double value);
	void syncSpeedControls(double value); // set slider + spin without re-applying
	// Multi-Cut, Up / Down: add `delta` to EVERY selected cut's own speed (so a
	// 1.0x and a 2.0x cut selected together become 1.2x and 2.2x, not both the
	// same), clamped to the slider's range. Nothing happens with no selection.
	void stepSelectedSpeed(double delta);

	// Every keyboard shortcut, registered rather than hard-wired, so the panel
	// can list and rebind them live.
	ShortcutRegistry *shortcuts_ = nullptr;
	QObject *mouseHistoryFilter_ = nullptr;
	ShortcutPanel *shortcutPanel_ = nullptr;
	void openShortcutPanel();

	// The menu bar (File / Edit / Add / View / Tools / Help). Items show their
	// shortcuts from the registry; Full-editing-only items grey in other modes.
	QMenuBar *menuBar_ = nullptr;
	QVector<QPair<QAction *, QString>> menuShortcutActs_; // action -> command id
	QVector<QAction *> fullOnlyActs_;
	QPushButton *devBtn_ = nullptr;
	QPushButton *openProjBtn_ = nullptr;
	QPushButton *saveProjBtn_ = nullptr;
	QPushButton *exportBtn_ = nullptr;
	QPushButton *closeBtn_ = nullptr;
	void buildMenuBar(QVBoxLayout *root);
	void refreshMenuLabels();
	void showAbout();
	// Append " (Ctrl+E)" to a button's tooltip from the registry, and keep it
	// right when the binding changes.
	void refreshShortcutHints();

	// The floating keyframe editor, created the first time it is asked for and
	// then kept, so it remembers its size and place.
	KeyframeEditor *keyEditor_ = nullptr;
	void openKeyframeEditor();
	void refreshKeyframeEditor(); // follow the selection / playhead

	// Transform rows (Zoom / Pos X / Pos Y / Rotation / Opacity) in order, so a
	// script running on the clip can mark the ones it drives.
	// Which pose properties a transform script is computing, for the Transform
	// row to mark. Reports rather than restyles: the rows are in the component
	// panel now.
	QStringList scriptDrivenPoseKeys(const TlClip &c, QString *tip) const;

	// Preview request pacing (see requestPreview in the .cpp): render the first
	// request at once, then at most one per timer interval, always the newest.
	void requestPreview(int sourceId, qint64 ms);
	void renderPendingPreview();
	// A frame the decode thread was asked for has arrived.
	void onPreviewFrameReady(int sourceId, qint64 ms);
	// Proxy build results, and the one-line status they put in the info label.
	void onProxyReady(int sourceId, const QString &proxyPath);
	void onProxyProgress(int sourceId, int percent);
	void updateProxyStatus();
	// The floating "where am I in the project" strip over the preview.
	void layOutOverview();
	void onTimelineViewChanged(qint64 totalMs, qint64 startMs, qint64 visibleMs, qint64 playheadMs);
	// Point a source's playback seeker at its proxy (deferred while playing).
	void applyProxyToPlayback(int sourceId, const QString &proxyPath);
	void flushPendingPlaybackProxies();
	// Start a source's filmstrip, reading frames from `fromPath`.
	void startFilmstrip(int sourceId, const QString &fromPath);

	// The Unsaved Changes prompt. Returns true when the caller may close.
	bool confirmDiscardOnClose();
	QString autosaveProjectPath() const; // "" when there is no project path yet

	// Undo/redo history (snapshot-based, coalesced via histTimer_).
	EditorSnapshot snapshot() const;
	void restoreSnapshot(const EditorSnapshot &s);
	void scheduleSnapshot();  // debounced: records after edits settle
	void captureSnapshot(); // histTimer_ fired — push if changed
	void commitSnapshot();  // capture immediately (a finished, discrete action)
	void updateUndoRedoButtons();

	// Voiceover helpers.
	void startVoiceoverCapture();     // actually opens the mic + (talk-along) plays
	void finishVoiceover();           // stop mic, create a clip from the take
	void updateVoiceoverAxis();       // keep the track's output-duration in sync
	qint64 outputDurationMs() const;  // trimmed/assembled output length
	qint64 currentOutputMs() const;   // output-time under the playhead right now
	QString voiceoverTempDir();       // per-session temp dir for takes (lazy)

	// Show/hide the right-hand properties panel, opening it wide enough that its
	// own controls are not clipped.
	void showInspector(bool on);
	// Size the preview/editing split to what the current mode actually needs.
	void applyModeSplit();

	// Timeline clipboard. Held by the window, not the view, so it survives
	// selection changes and outlives any one clip.
	void copySelectedClips(bool cut);
	void pasteClips();
	void pasteClipInstances(qint64 atMs = -1);
	QVector<TimelineView::ClipboardEntry> clipboard_;
	// True if the system clipboard holds something this editor could place
	// (ClipboardPaste.hpp: files, sound, a picture, a link or words).
	bool systemClipboardHasPaste() const;
	// Add > Paste: what the system clipboard holds, at `atMs`, on the best-fit
	// lane (PastePlacement.hpp) -- the first lane free for it, or a new one on
	// top. False, having said why, when it holds nothing usable. A link ends
	// later, once its download has; a video PAGE goes to yt-dlp.
	bool pasteSystemClipboard(qint64 atMs);
	// Media files at `atMs`: pictures one after another on one lane, sounds on
	// an audio lane from the same point, each lane the best fit; one undo step.
	bool pasteMediaFiles(const QStringList &paths, qint64 atMs);
	void pasteLink(const QUrl &url, qint64 atMs);
	void pasteText(const QString &text, qint64 atMs);
	// The clip a media file makes -- its source added, or reused when it is
	// already loaded -- with outStartMs at 0, and whether it is a sound (which
	// goes on an audio lane). nullopt when it could not be read; already said.
	std::optional<TlClip> mediaClipForFile(const QString &path, bool *isAudio);
	// Something pasted without a file behind it has to be given one: the
	// project stores sources by PATH, and the exporter re-reads that path on a
	// worker thread. In the app's own folder rather than a temp dir, so a
	// project saved today still opens tomorrow. A free name ending in `ext`;
	// empty on failure, with *why.
	static QString pastedFilePath(const QString &ext, QString *why);
	static QString writePastedImage(const QImage &img, QString *why);
	LinkDownload *linkDownload_ = nullptr; // a pasted link being fetched
	QProgressDialog *linkProgress_ = nullptr;
	// A whole track on the clipboard, from Ctrl+C with a track header selected.
	// Its own slot rather than a list of clips: a track carries its name, colour,
	// lock/hide/mute and ripple setting too, and pasting it as loose clips would
	// drop all of that on the floor.
	TlTrack trackClipboard_;
	bool haveTrackClipboard_ = false;
	int trackCopiedFrom_ = -1; // where it came from, so the copy lands above it
	quint64 copySeq_ = 0;       // bumped when clips are copied inside Harpia
	quint64 trackCopySeq_ = 0;  // ...and when a whole track is
	quint64 systemCopySeq_ = 0; // bumped when the system clipboard changes
	// ...and whether Harpia was the app in front when it did: a copy made
	// inside Harpia (a clip name, a line of the Inspector), not elsewhere.
	bool systemCopyHere_ = false;
	quint64 seqCounter_ = 0;    // the tick all of the above are stamped from
	QSplitter *hsplit_ = nullptr;   // preview+editing | inspector
	QSplitter *vsplit_ = nullptr;   // preview / editing area
	QWidget *bottomPane_ = nullptr; // mode bar + mode stack + audio + buttons


	void refreshPreviewAtPlayhead(); // re-render at the current position
	void showFrame(int sourceId, qint64 ms);
	void joinExport();
	QString exportSettingsSummary(const ClipExporter::Options &options) const;
	void startPlayback();
	void stopPlayback();
	void stopAtTimelineEnd(qint64 endMs);
	// The three editor modes map 1:1 onto stack_ page indices.
	enum class EditMode { Trim = 0, MultiCut = 1, Full = 2 };
	void setEditMode(EditMode mode);
	EditMode mode() const;
	bool multiCut() const;   // mode() == MultiCut
	bool fullEdit() const;   // mode() == Full

	// ---- Layouts (the Layout dropdown): one choice for every mode ----
	//   Standard  the preview over the editing area, the Inspector on the right
	//   Vertical  editing area | Inspector | a tall preview column, with the
	//             toolbar across the top -- made for vertical (9:16) videos,
	//             which leave most of a wide preview black
	// Switching moves the same widgets between the splitters; nothing is
	// rebuilt, so every connection and every bit of state survives it.
	enum class EditorLayout { Standard = 0, Vertical = 1 };
	EditorLayout editorLayout_ = EditorLayout::Standard;
	QComboBox *layoutCombo_ = nullptr;
	QVBoxLayout *rootLayout_ = nullptr;
	QWidget *topPane_ = nullptr;      // the preview, and in Standard the toolbar under it
	QVBoxLayout *topLayout_ = nullptr;
	QWidget *barHost_ = nullptr;      // the toolbar
	EditorLayout savedEditorLayout() const;
	void setEditorLayout(EditorLayout l); // rearranges and syncs the dropdown; saves nothing
	void sizeVerticalLayout();             // the three columns' widths
	// The editing area for the mode and layout: in Vertical, Trim's bar and
	// Multi-Cut's tracks are drawn twice as tall, and they keep their own
	// height with the spare room under everything rather than between them
	// and the audio section. Full editing's timeline fills the column.
	void adaptEditingArea();
	QVBoxLayout *bottomLayout_ = nullptr;
	QSpacerItem *bottomFill_ = nullptr; // takes the spare room, in Vertical only
	// The pane holding the editing area in hsplit_: the preview/editing split
	// in Standard, the editing area itself in Vertical.
	QWidget *editingAreaPane() const;
	int inspectorWidth() const;
	void setInspectorWidth(int want); // the difference comes out of the editing area
	// Full-mode timeline preview: composite every visible track at an output time
	// and push the result (through the effect chain) into the preview canvas.
	void onTimelineScrub(qint64 outMs);
	void onTimelineHoverScrub(qint64 outMs);
	void showTimelineFrame(qint64 outMs);
	PreviewRenderWarning *previewRenderWarning_ = nullptr;
	void addActiveSourceToTimeline(); // "Add to timeline" for the active source
	// ---- Audio on the timeline (Full editing) ----
	// Register an audio-only file as a source (decoded to a session WAV so the
	// waveform, trimming and the export mix all work uniformly). -1 on failure.
	int addAudioSource(const QString &path, int replaceMissingId = -1);
	// The 48k WAV proxy for a source's audio, decoding it on first use. Empty if
	// that source has no audio. Used for clip waveforms.
	QString audioProxyFor(int sourceId);
	QHash<int, QString> audioProxy_;
	// Sources whose audio proxy is being decoded on the pool right now, so a
	// second click on "Audio from X" waits for the first instead of racing it.
	// ---- Still images as clips ----
	// Registered as sources with no decoder; the frame providers serve the cached
	// QImage for every timestamp. -1 on failure.
	int addImageSource(const QString &path, int replaceMissingId = -1);
	// Built from what can actually be opened, so the dialog never offers a
	// format the editor would then refuse.
	// ---- Finished preview frames -----------------------------------------
	// Composited frames kept in RAM, keyed by everything that decides what a
	// frame looks like (previewSignature): going back to a spot, stepping
	// frames back and forth or hovering over the same place again costs a
	// lookup instead of a decode and a composite. Self-checking -- a frame is
	// only reused when every clip on screen at that instant is unchanged -- so
	// no edit can show a stale picture. Only frames whose every source frame
	// was exact are kept.
	QCache<QByteArray, QImage> previewFrames_;
	quint64 previewGen_ = 1;     // media, scripts, shaders: bumped when they change
	bool frameCacheable_ = true; // cleared while composing if a frame was not exact
	static constexpr int kPreviewCacheMB = 2048;
	QByteArray previewSignature(const TimelineModel &m, qint64 outMs, QSize render, QSize logical) const;
	void invalidatePreviewCache();
	QHash<int, QImage> stillImages_; // sourceId -> working copy (<= kStillWorkingMax, see StillWeight.hpp)
	QHash<int, QSize> stillSizes_;   // sourceId -> the ORIGINAL's size, what geometry is measured in
	QHash<int, QImage> stillPreview_; // sourceId -> copy sized for the current preview
	QSize stillPreviewFor_;           // the render size stillPreview_ was made for
	const QImage &stillForPreview(int sourceId, QSize render);
	QSize stillSize(int sourceId) const; // original size, or empty when not a still
	void warnHeavyStill(const QString &path, QSize px, qint64 bytes);
	// Playback decode state, keyed by source and (track * 2 + transition slot)
	// -- see TimelineCompositor::FrameProvider. Track 0 / slot 0 of each
	// source uses the source's own seeker; the other stacks get their own,
	// opened lazily on the same file, because a roll-forward decoder can only
	// be in one place at a time.
	std::map<quint64, std::unique_ptr<FrameSeeker>> playSeekers_;
	// Where each source's playback decoders read from — the original until a
	// proxy is built for it, the proxy afterwards.
	QHash<int, QString> playbackPath_;
	// (source, track) -> one key. Both halves are small; the shift is plenty.
	static quint64 playKey(int sourceId, int track)
	{
		return (quint64(quint32(sourceId)) << 32) | quint32(track);
	}
	// The decoder for one stack, creating it on first use. Null if the source
	// is gone or the file will not open.
	FrameSeeker *playSeekerFor(int sourceId, int track, int decoderSlot = 0);
	void addImageClip();
	// A video or image dropped from the desktop onto the timeline lanes.
	void onFilesDroppedOnTimeline(const QStringList &paths, int track, int newTrackAt,
				      qint64 outMs);
#ifdef HARPIA_HAVE_XA1
	void importRemoteTimelineSound(const AudioLibRemoteServerSound &sound, int track, int newTrackAt,
				   qint64 outMs);
#endif
	void addEffectClip(); // toolbar: drop an effect clip on an effect track

	// The effect-clip Inspector used to be here: a type combo, a parameter form
	// and a keyframe list. Every effect is a component now, so an effect clip is
	// edited in the component list like anything else — and can hold several at
	// once, which the single-type panel could not express.

	void addAudioClipFromSource(int sourceId, qint64 outMs = -1, int track = -1, int newTrackAt = -1);
	void onAddAudioClicked();                  // "Add audio ▾" menu
	// The Add menu (Full editing): one button, everything that puts something
	// new on the timeline as its entries.
	QPushButton *addMenuBtn_ = nullptr;
	QAction *addLibraryAct_ = nullptr;
	QAction *addTextAct_ = nullptr;
	QAction *addRandomTextAct_ = nullptr;
	QAction *subtitleAct_ = nullptr;
	QAction *addAudioAct_ = nullptr;
	QAction *addImageAct_ = nullptr;
	QAction *pasteAct_ = nullptr;       // Add > Paste; greyed when nothing on the clipboard can be placed
	QAction *addFxClipAct_ = nullptr;   // "Effect clip" -> an effect CLIP
#ifdef HARPIA_HAVE_YTDLP
	UrlDownloadDialog *urlDialog_ = nullptr;
	void openUrlDownload();
#endif
	QString sessionAudioDir(); // per-session temp dir for decoded proxies

	// ---- Direct manipulation of the selected clip in the preview ----
	// Drag repositions, wheel zooms about the cursor. When the clip is
	// keyframed (or auto-key is on) the edit lands on a keyframe at the
	// playhead; otherwise it updates the clip's static pose.
	void onPreviewTransformDrag(double dxNorm, double dyNorm);
	// The pose a grip drag started from. A resize reports how far the grip has
	// moved SINCE THE PRESS, so applying it to the live pose every mouse-move
	// would compound and the clip would fly away.
	TlTransform xfGestureBase_;
	bool xfGestureActive_ = false;
	void onPreviewTransformZoom(double factor, double cursorXNorm, double cursorYNorm);
	TlTransform previewClipTransform(const TlClip &clip, qint64 time) const;
	void applySelectedClipTransform(const TlTransform &tf, bool manualVertical = false);
	void syncPreviewTransformTarget(bool refreshPath = true); // arm/disarm + refresh the outline
	// The selected clip's position keys drawn on the preview, to click, drag,
	// add to and delete from. Refreshed with the outline above.
	void refreshMotionPath();
	// Every position key of the selected clip curved or straight (one undo step).
	void setSelectedClipPathCurved(bool curved);
	void motionPathKeyMenu(int keyId, const QPoint &globalPos);
	void deleteMotionPathKey(int keyId);
	int pathKeyPicked_ = -1;
	// The Trim/Multi-Cut crop was on when Full editing (which has no crop)
	// switched it off: it is saved as on, and comes back on leaving Full.
	bool trimCropWanted_ = false; // the key last clicked on the path (TlClip::keys index), -1 = none
	// A clip's own pixel size (text measured, image, or the cropped source).
	// Every canvas-geometry question goes through this one answer.
	// Not const: sourceById() is not, and adding a const overload of the media
	// pool purely to satisfy this would be the tail wagging the dog.
	QSize clipNaturalSize(const TlClip &c);
	// How a "Zoom here" is shaped. One set for the window, so repeated zooms
	// in a project match each other rather than each having its own timing.
	static int openCount_;
	ZoomSettings zoomSettings_;
	// Keyframe-lane geometry from the Dev panel, kept here because the editor
	// it applies to is a dialog that only exists while it is open.
	KeyframeLayoutParams keyframeLayout_ = DevPanel::loadKeyframe();
	// applyModeSplit() has run against the window's real (maximised) size.
	bool modeSplitSized_ = false;
	bool shownOnce_ = false; // showEvent's one-time full-screen re-assert
	// "Zoom here" from the preview's right-click menu: write a push-in to the
	// clicked point onto the selected clip, as ordinary Transform keyframes.
	void addZoomAtPreviewPoint(double canvasXNorm, double canvasYNorm);
	qint64 timelinePlayheadMs() const;
	// Playhead clamped inside the selected clip: where an edit applies AND is
	// previewed, so the two can never disagree.
	qint64 timelineEditMs() const;

	// ---- Preview quality ----
	// Compositing, decoding and the shader chain all scale with the rendered
	// size, so dropping it is the cheapest way to make a heavy timeline scrub
	// smoothly. The project's real size is untouched — this only affects what is
	// drawn on screen, never the export.
	enum class PreviewQuality { Auto = 0, Full, Half, Quarter };
	PreviewQuality previewQuality_ = PreviewQuality::Auto;
	QComboBox *previewQualityCombo_ = nullptr;
	// Size to render the preview at, for a given project canvas.
	QSize previewRenderSize(QSize canvas) const;
	// The instant the INSPECTOR is describing. -1 = the playhead, which is the
	// normal case; while the pointer is over the timeline it is the frame under
	// the pointer, so the numbers agree with the picture the preview is already
	// showing there.
	//
	// Display paths read inspectTimeMs(); EDIT paths keep asking for the
	// playhead outright. That split is the whole safety property: hovering must
	// never move where a keyframe would be written.
	qint64 hoverInspectMs_ = -1;
	qint64 inspectTimeMs() const;
	void highlightKeyAt(qint64 atMs);
	void setHoverInspect(qint64 outMs); // -1 to go back to the playhead

	bool autoKeyframe_ = false; // record a keyframe on every transform edit
	void updateInfoLabel();
	bool hasUnsavedEdits() const;

	QString inPath_;
	bool valid_ = false;

	// ---- Sources (multi-video mixing) ----
	std::vector<EditorSource> sources_;
	int activeSourceId_ = -1;
	int nextSourceId_ = 0;
	QListWidget *sourceList_ = nullptr;      // "Sources" tab of the floating panel
	QListWidget *libraryList_ = nullptr;     // "Library" tab (existing recordings)
	QTabWidget *sourcesTabs_ = nullptr;
#ifdef HARPIA_HAVE_XA1
	AudioLibRemoteServerBrowser *remoteAudioBrowser_ = nullptr;
#endif
	QWidget *multiCutSourceRow_ = nullptr;  // source picker above the Multi-Cut tracks
	QComboBox *multiCutSourceCombo_ = nullptr;
	void refreshMultiCutSources();
	QStringList libraryFolders_;             // app recording folders to scan
	ThumbnailCache *thumbCache_ = nullptr;   // async thumbnails for the Library tab
	QWidget *sourcesPanel_ = nullptr;        // floating, toggleable tool window
	QPushButton *sourcesBtn_ = nullptr;      // toolbar toggle
	bool sourcesPlaced_ = false;             // has the panel been positioned yet?
	bool sourcesFirstShown_ = false;         // gate the one-time initial show
	void showSourcesPanel(std::optional<QPoint> clickPosition = std::nullopt);
	void showSourceFileMenu(QListWidget *list, const QPoint &pos);
	// The "nothing loaded yet" panel: shown while there are no sources, hidden
	// the moment one arrives, and kept centred over the preview.
	QWidget *emptyPanel_ = nullptr;
	QWidget *emptyPanelContent_ = nullptr;
	QWidget *recentProjectsPanel_ = nullptr;
	QVector<QPushButton *> recentProjectButtons_;
	void buildEmptyPanel();
	void refreshRecentProjects();
	void layOutEmptyPanel();
	void updateEmptyState();
	bool projectIsEmpty() const;
	// True only while applyProjectJson is rebuilding the editor. Suppresses the
	// per-file error box, which would otherwise run a nested event loop in the
	// middle of a half-applied project, once per missing file.
	class LoadingScope;
	LoadingDialog *loadingDialog_ = nullptr; // owned by the outer loading scope
	int loadingCompleted_ = 0;
	int loadingTotal_ = 0;
	quint64 projectLoadGeneration_ = 0;
	QVector<std::function<void()>> afterLoading_;
	bool deferUntilLoaded(std::function<void()> callback);
	bool loadingProject_ = false;
	QStringList loadFailures_; // files a load could not read, reported together
	QString clipLabel(const TlClip &c) const;
	EditorSource *sourceById(int id);
	QListWidgetItem *sourceRowForId(int id) const; // the Sources list row for a source
	// The source already open for this file, or nullptr. Two callers were
	// writing this loop themselves and both rebuilt a QFileInfo for the SEARCH
	// path on every iteration; here it is built once.
	EditorSource *sourceByPath(const QString &path, bool includeLibrarySlots = true);
	EditorSource *activeSource();
	FrameSeeker *seekerFor(int id); // nullptr if unknown
	int addSource(const QString &path, int replaceMissingId = -1); // opens + starts filmstrip; -1 on failure
	int sourceImportId(int replaceMissingId);
	void storeSource(EditorSource &&source);
	void locateProjectSource(int sourceId);
	bool relinkProjectSource(int sourceId, const QString &path);
	void setActiveSource(int id);       // swap what the Source track/preview shows
	void refreshSourceList();           // rebuild the sidebar rows
	bool sourceInUse(int id) const;     // any cut references this source?

	FrameSeeker *seeker_ = nullptr; // non-owning: the ACTIVE source's decoder
	PreviewCanvas *canvas_ = nullptr;
	Timeline *timeline_ = nullptr;
	TrackEditor *tracks_ = nullptr;
	TimelineView *timelineView_ = nullptr; // "Full editing" multi-track timeline
	QStackedWidget *stack_ = nullptr;
	QPushButton *trimModeBtn_ = nullptr;
	QPushButton *cutModeBtn_ = nullptr;
	QPushButton *fullModeBtn_ = nullptr;
	// Trim / Multi-Cut -> Full editing, keeping every cut boundary as its own
	// clip. Hidden in Full editing, which is the destination.
	QPushButton *sendToFullBtn_ = nullptr;
	void sendToFullEditing();
	QCheckBox *cropToggle_ = nullptr;
	QPushButton *audioHeader_ = nullptr; // voiceover disclosure (hidden in Full mode)
	QWidget *audioBody_ = nullptr;
	bool audioExpandedBeforeFull_ = false; // restore audio foldout when leaving Full
	bool timelineSeeded_ = false;          // seeded the timeline with the first source once
	DevPanel *devPanel_ = nullptr; // lazily created, non-modal
	QLabel *infoLabel_ = nullptr;
	QLabel *cursorTimeLabel_ = nullptr; // preview time under the cursor/playhead

	// Right-side inspector (fills the dead space beside portrait previews):
	// live properties of the selected cut / trim range. Collapsible.
	QWidget *inspector_ = nullptr;
	// The Inspector's two tabs. The panel holds two different kinds of thing --
	// the project's own facts and settings, true whatever is selected, and the
	// properties of the clip being worked on -- and stacked in one column the
	// clip you had just clicked sat below a screenful of project metadata.
	QTabWidget *insTabs_ = nullptr;
	QLabel *clipEmpty_ = nullptr; // "select a clip", shown when nothing is
	QLabel *srcEmpty_ = nullptr;  // the same, on the Source tab
	QWidget *srcForm_ = nullptr;  // the five range rows, hidden wholesale
	static constexpr int kInsTabProject = 0;
	static constexpr int kInsTabClip = 1;
	static constexpr int kInsTabSource = 2;
	static constexpr int kInsTabSounds = 3;
	// The inspector tabs are refreshed when they are on screen; an edit made
	// while one is hidden (every mouse move of a drag) only marks it, and it
	// catches up when shown.
	bool insTabShowing(int tab) const;
	void refreshShownInspectorTab();
	bool clipTabDirty_ = false;
	bool soundsTabDirty_ = false;
	bool tagsDirty_ = false;

	// Sounds for events (timeline/SoundRules.hpp): the Sounds tab lists the
	// project's rules; every timeline change rebuilds the clips they make.
	struct SoundRow {
		int id = 0;
		QCheckBox *on = nullptr;
		QComboBox *trigger = nullptr;
		QComboBox *lane = nullptr;
		QPushButton *sound = nullptr;
		QSpinBox *volume = nullptr;
		QSpinBox *offset = nullptr;
		QSpinBox *maxLen = nullptr;
	};
	QVBoxLayout *soundsLayout_ = nullptr; // the tab
	QWidget *soundsList_ = nullptr;       // the rows, rebuilt when the rule set changes
	QLabel *soundsEmpty_ = nullptr;
	QPushButton *soundsFreezeBtn_ = nullptr;
	QVector<SoundRow> soundRows_;
	QHash<int, QVector<float>> soundPeaks_;  // per sound source: its waveform

	AudioPreview *soundPreview_ = nullptr;   // the ▶ on a row: the same output path as playback
	void buildSoundsTab(QVBoxLayout *into);
	void rebuildSoundsTab();                 // rows follow the model's rules
	void fillTriggerCombo(QComboBox *cb, const TlSoundRule &r);
	void applySoundRules();                  // regenerate the derived clips (no signal)
	SoundInfo soundInfoFor(int sourceId);
	// A menu at `at`: the built-in sounds, the sounds already in the project,
	// and "Audio file…". Returns the source id, or -1 for cancel.
	int pickSound(const QPoint &at, QString *name);
	int librarySoundSource(const QString &slot); // the project's source for a library slot, made on demand
	void refreshLibrarySources();                // re-point slot sources after the library changed
	void openSoundLibrary();
	void previewWav(const QString &wav);
	void savePreset();
	void loadPreset(const QString &name);
	void onSoundForClip(int track, int clip, bool everyKind);
	void onSoundForTransition(int track, int clip, bool thisTypeOnly);
	void addSoundRule(TlSoundRule r, int sourceId, const QString &name);
	void editSoundRule(int id, const std::function<void(TlSoundRule &)> &fn);
	void previewSound(int sourceId);
	void freezeSounds();
	void showSoundsTab();

	// Tags (TlTag): a Tags section on the Project tab (name, colour, a sound
	// for the tag, delete) and a tag field on the Clip tab that applies to
	// every selected clip.
	QWidget *tagsList_ = nullptr;      // project tab rows, rebuilt when the tag set changes
	QLineEdit *newTagEdit_ = nullptr;
	QVector<int> tagRowIds_;
	QWidget *clipTagsBox_ = nullptr;   // clip tab
	ToolbarLayout *toolbar_ = nullptr;   // the one toolbar under the preview
	QWidget *clipTailBox_ = nullptr;   // clip tab: Animation + Tags, below the components
	QLabel *clipTagChips_ = nullptr;   // the selected clips' tags, click x to remove
	QLineEdit *clipTagEdit_ = nullptr; // type a name, Enter
	QStringListModel *tagNames_ = nullptr; // completer source
	void buildTagsSection(QVBoxLayout *into);
	void rebuildTagsSection();
	void syncClipTags();
	void tagSelection(int tagId, bool on); // every selected clip on an unlocked lane
	QPushButton *inspectorBtn_ = nullptr; // toolbar toggle (show/hide the panel)
	QLabel *inspTitle_ = nullptr;
	QLabel *inspInMs_ = nullptr;
	QLabel *inspOutMs_ = nullptr;
	QLabel *inspSrcLen_ = nullptr;
	QLabel *inspSpeed_ = nullptr;
	QLabel *inspOutLen_ = nullptr;
	QLabel *inspHint_ = nullptr;
	void updateInspector(); // refresh the inspector from the current selection
	void revealInspector(); // "Show in inspector": open the panel + refresh it
	QString baseInfo_; // static file info; extended with cut stats in Multi-Cut

	// ---- Full-editing clip inspector (transform + keyframes + text style) ----
	// Built once and kept in sync with the selected clip (shown only in Full
	// editing when a clip is selected), so dragging a slider never rebuilds it.
	QWidget *clipBox_ = nullptr;
	// The pose spin boxes used to live here. They are the pinned Transform row
	// in ComponentPanel now; the clip's fields are unchanged and still what the
	// preview drag, the keyframe editor and the project format all write.
	QCheckBox *autoKeyChk_ = nullptr;
	QListWidget *keyList_ = nullptr; // every keyframe on the selected clip
	QLabel *keyInfo_ = nullptr;
	QWidget *textBox_ = nullptr; // text-clip style controls
	// Batch style: with a caption lane's header selected (and no clip), the
	// text controls edit EVERY caption on that lane. -1 = not in batch mode.
	int captionLaneTrack_ = -1;
	// Several text clips selected: the Text section's style controls style
	// all of them; the Inspector still shows the clicked one, whose words the
	// text box edits alone. textBatchNote_ says so.
	QVector<QPair<int, int>> selectedTextBatch() const; // >= 2 selected texts, else empty
	QLabel *textBatchNote_ = nullptr;
	QWidget *captionLaneBox_ = nullptr;
	QLabel *captionLaneTitle_ = nullptr;
	QComboBox *captionLanePos_ = nullptr;
	QDoubleSpinBox *captionLaneX_ = nullptr;
	QDoubleSpinBox *captionLaneY_ = nullptr;
	int captionLaneForBatch() const;       // the lane batch mode would edit, or -1
	const TlClip *inspectedClip() const;   // the selected clip, or the lane's first caption
	void syncTextInspector(const TlClip &c);
	QPlainTextEdit *textEdit_ = nullptr;
	QWidget *quickTagsRow_ = nullptr; // B, I, U... over the text box; hidden for a whole lane
	// Text variations (timeline/TextVariations.hpp): the alternatives list and
	// the preview switcher. previewVariant_ is which option of the SELECTED
	// text clip the preview shows -- 0 is its own text -- and never changes
	// what is saved; a new selection puts it back to 0.
	QWidget *variationsBox_ = nullptr;
	InspectorSection *textSection_ = nullptr; // titled "Text" or "Random text"
	// Random clip (timeline/ClipVariations.hpp): the slot's footage choices,
	// one version of the video each. One row per choice with source, timestamp,
	// preview and removal controls, made when the count changes and updated on
	// every other sync (a slip renames the shown one on every mouse move).
	QWidget *randomClipBox_ = nullptr;
	QVBoxLayout *randomClipRows_ = nullptr;
	QVector<QToolButton *> randomClipPicks_;
	QVector<QPushButton *> randomClipDels_;
	QVector<QToolButton *> randomClipThumbs_;
	QVector<QPushButton *> randomClipSlips_;
	QVector<QPushButton *> randomClipPositions_;
	QVector<QLabel *> randomClipTimes_;
	QLabel *randomClipCount_ = nullptr;
	QPushButton *randomClipPrev_ = nullptr;
	QPushButton *randomClipNext_ = nullptr;
	QPushButton *randomClipAdd_ = nullptr;
	QPushButton *randomClipCompare_ = nullptr;
	QPushButton *randomClipIndependent_ = nullptr;
	std::optional<TlClipOption> randomClipClipboard_; // source IDs belong to this project's media pool
	quint64 randomClipCopySeq_ = 0;
	void buildRandomClipSection(QVBoxLayout *clipOuter);
	void compareRandomClipOptions();
	void syncRandomClipInspector(const TlClip &c);
	void refreshRandomClipThumbnails(int sourceId = -1);
	void refreshRandomClipSourceIcons(int sourceId = -1);
	void showRandomClipOptionMenu(int option, const QPoint &position);
	QString randomClipPasteError(const TlClip &clip, int track);
	void pasteRandomClipOption(int after = -1);
	void showRandomClipPositionMenu(int option, const QPoint &position);
	void showRandomClipOption(int k);
	// A file's waveform (loadPeaks at 600), kept: flipping through a Random
	// clip's choices on an audio lane reads each file once, not every time.
	QVector<float> randomClipPeaks(const QString &path);
	QHash<QString, QVector<float>> randomClipPeaks_; // by path, size and time
	void addRandomClipOption(int sourceId);
	void removeRandomClipOption(int k);
	void importRandomClipOption();
	void fillRandomClipAddMenu(QMenu *menu);
	void fillRandomClipSourceMenu(QMenu *menu, int k);
	void editRandomClipOption(int k, int sourceId = -1);
	void importRandomClipOptionSource(int k);
	QString sourceLabel(int sourceId) const; // its file name, no folder
	QString sourceMomentIdentity(int sourceId) const;
	QLabel *textMainCap_ = nullptr;  // "Text 1", over the main text of a Random text
	QVBoxLayout *variantListLayout_ = nullptr;
	QVector<QWidget *> variantRows_;
	QVector<QPlainTextEdit *> variantEdits_; // Text 2, 3… of the selected Random text
	QPointer<QPlainTextEdit> tagTarget_;     // where the quick-tag buttons type
	void rebuildVariantEditors(int count);
	void showPreviewVariant(int option);
	void addVariantText();
	void removeVariantText(int index);
	QLabel *variantLabel_ = nullptr;
	QPushButton *variantPrev_ = nullptr;
	QPushButton *variantNext_ = nullptr;
	int previewVariant_ = 0;
	void syncVariationsInspector(const TlClip &c, bool texts = true);
	// Saved variation lists (timeline/VariationPresets.hpp): a name and the
	// alternatives, put back on any caption from the Variations box.
	QComboBox *variationPresetCombo_ = nullptr;
	QString variationPresetsPath() const;
	void refreshVariationPresets();
	void applyVariationPreset(const QString &name);
	void saveVariationPresetFromSelection();
	void deleteSelectedVariationPreset();
	void stepPreviewVariant(int delta);
	// The timeline as the preview shows it: the model, with the selected text
	// clip on the variation being previewed.
	TimelineModel previewModel() const;
	QFontComboBox *fontCombo_ = nullptr;
	QSpinBox *fontSizeSpin_ = nullptr;
	QCheckBox *boldChk_ = nullptr;
	QCheckBox *italicChk_ = nullptr;
	QCheckBox *titleCaseChk_ = nullptr;
	QButtonGroup *alignButtons_ = nullptr;
	QButtonGroup *verticalAlignButtons_ = nullptr;
	QPushButton *textColorBtn_ = nullptr;
	QDoubleSpinBox *outlineWSpin_ = nullptr;
	QPushButton *outlineColorBtn_ = nullptr;
	// The form the text rows live in. Held because the background-box rows are
	// hidden AS ROWS when the box is off, and a QFormLayout can only do that
	// through the layout itself -- hiding the field leaves its label behind.
	QFormLayout *textForm_ = nullptr;
	QCheckBox *boxChk_ = nullptr;
	QComboBox *boxShapeCombo_ = nullptr;
	QPushButton *boxColorBtn_ = nullptr;
	QSpinBox *boxPadXSpin_ = nullptr;
	QSpinBox *boxPadYSpin_ = nullptr;
	QSpinBox *boxRadiusSpin_ = nullptr;
	QWidget *boxOpacityRow_ = nullptr;
	QSlider *boxOpacitySlider_ = nullptr;
	QLabel *boxOpacityValue_ = nullptr;
	// Subtitles from speech (Full editing): the dialog does the work and hands
	// back aligned caption clips; the window puts them on a "Subtitles" lane as
	// one undo step.
	SubtitleDialog *subtitleDialog_ = nullptr;
	// Text to speech (Add menu): the dialog makes the narration and hands it
	// to addSpeechClips().
	class TtsDialog *ttsDialog_ = nullptr;
	QAction *ttsAct_ = nullptr;
	void openTextToSpeech();
	void updateTtsFitTarget(); // the timeline selection, for Fit to selection
	class TtsEngine *respeakEngine_ = nullptr;
	int respeakLink_ = 0;
	QString respeakText_;
	void finishRespeak(const TtsResult &result);
	QPointer<class ErrorLogsPanel> errorLogs_; // Help > Error logs
	void openSubtitles();
	void addSubtitleClips(const QVector<TlClip> &clips, const QString &summary);
	QPushButton *snapBtn_ = nullptr;    // magnet toggle, Full mode only
	QPushButton *fitBtn_ = nullptr;     // zoom-to-fit, Full mode only
	// Randomise clip order (Full editing): the button opens a small tool
	// window with the options; the window's own button, or Ctrl+R with it
	// closed, does a shuffle with whatever the options say. Options persist.
	QPushButton *randomBtn_ = nullptr;
	QWidget *randomPanel_ = nullptr;
	QButtonGroup *randomKeep_ = nullptr;      // Keep::None/First/Last/FirstAndLast
	QCheckBox *randomSelectedOnly_ = nullptr;
	QCheckBox *randomAvoidSame_ = nullptr;
	QComboBox *randomStrength_ = nullptr;
	QLabel *randomStatus_ = nullptr;          // "Moved 7 of 9 clips"
	void openRandomizePanel();
	ShuffleOptions randomizeOptions() const;  // from the panel, or the saved settings
	void randomizeClips(bool selectedOnly = false); // one shuffle, one undo step
	void randomizeCuts();                           // the Multi-Cut version: the cut list
	QAction *randomizeAct_ = nullptr;               // Edit > Randomize clips…

	// The editing console (Full editing): a line of JavaScript against the
	// timeline -- see EditConsole.hpp for the object model. A tool window with
	// the output above and the line below; Up/Down walk the history. Each
	// line runs against a copy of the model and is swapped in as ONE undo
	// step; a line that fails changes nothing. Templates are *.js files in
	// the templates folder, run with run("name") or from the Templates menu.
	QWidget *consolePanel_ = nullptr;
	QPlainTextEdit *consoleOut_ = nullptr;
	QLineEdit *consoleIn_ = nullptr;
	QStringList consoleHistory_;
	int consoleHistIdx_ = -1; // -1 = past the newest entry (typing fresh)
	QString consoleDraft_;    // what was being typed before walking the history
	// Autocomplete: a list under the line, filled from EditConsole::completions
	// as you type. Up/Down pick, Tab or Enter take the pick, Esc dismisses.
	QListWidget *consolePopup_ = nullptr;
	QString consolePartial_;  // the piece a chosen entry replaces
	void refreshConsoleCompletions();
	void acceptConsoleCompletion();
	void hideConsoleCompletions();
	// The preview's right-click menu: align the selected clip's rect to the
	// canvas (centre, edges, fit, fill, reset).
	void alignSelectedClip(int how);
	void openConsole();
	void runConsoleLine(const QString &line);
	// The console's line colours: what you typed, what came back, why it
	// failed, what got applied, and the help table.
	enum class ConsoleTone { Plain, Command, Comment, Error, Success, Help };
	void consolePrint(const QString &text, ConsoleTone tone = ConsoleTone::Plain);
	void consolePrint(const QString &text, bool isError)
	{
		consolePrint(text, isError ? ConsoleTone::Error : ConsoleTone::Plain);
	}
	QString consoleTemplatesDir() const;
	QStringList consoleTemplateNames() const;
	void saveConsoleTemplate();
	bool syncingClip_ = false;          // guard while pushing values into the UI

	// ---- Project inspector (metadata for the whole edit, not one clip) ----
	QString projectPath_;      // "" until saved/opened
	QString projectAuthor_;
	QDateTime projectCreated_;
	QDateTime lastAutosave_;
	QColor savedProjectBackground_ = Qt::black;
	QTimer *autosaveTimer_ = nullptr;
	QWidget *projectBox_ = nullptr;
	QLabel *pjName_ = nullptr;
	QLabel *pjLocation_ = nullptr;
	QLabel *pjCreated_ = nullptr;
	QLabel *pjSaved_ = nullptr;
	QLabel *pjVersion_ = nullptr;
	QLabel *pjFormat_ = nullptr;   // resolution @ fps
	QLabel *pjSize_ = nullptr;
	QLabel *pjAutosave_ = nullptr;
	QLineEdit *pjAuthor_ = nullptr;
	QCheckBox *autosaveChk_ = nullptr;

	// ---- Project output format -------------------------------------------
	// Both are "unset means follow the first source", which is what the editor
	// always did. Setting either pins it: the canvas and the frame rate stop
	// changing under you when you add a clip shot on a different camera.
	QSize projCanvas_;         // invalid = auto
	double projFps_ = 0.0;     // <= 0 = auto
	// "Custom" is a CHOICE, not a deduction. Inferring it from the value alone
	// meant that picking Custom while the size happened to equal a preset
	// bounced the combo straight back to that preset, so the width and height
	// boxes could never be opened at all.
	bool projResCustom_ = false;
	bool projFpsCustom_ = false;
	QComboBox *pjResCombo_ = nullptr;
	QSpinBox *pjResW_ = nullptr;
	QSpinBox *pjResH_ = nullptr;
	QWidget *pjResCustom_ = nullptr;
	QComboBox *pjFpsCombo_ = nullptr;
	QDoubleSpinBox *pjFpsSpin_ = nullptr;
	QPushButton *pjBackgroundButton_ = nullptr;
	QFormLayout *pjFmtForm_ = nullptr; // owns the two Custom rows
	QLabel *pjAspect_ = nullptr;
	QLabel *pjFormatWarn_ = nullptr;
	bool syncingProject_ = false;

	void buildProjectInspector(QVBoxLayout *into);
	void refreshProjectInspector();
	void syncProjectFormatControls(); // push the current values into the widgets
	void syncProjectBackgroundControl();
	void applyProjectFormat();        // read the widgets, re-render, re-measure
	void refreshProjectFormat();
	void onNewProject();
	void startNewProject(bool fromPreset);
	void openProjectPresets();
	bool configureProjectPreset(ProjectPreset &preset, bool creatingProject);
	void applyProjectPreset(const ProjectPreset &preset, bool creatingProject);
	int sourceForPresetSound(const SoundRef &ref);
	void onSaveProjectAs();
	void openProjectWithDialogs(const QString &path, bool showSuccess = true);
	// `quiet` suppresses the legacy wrong-source question and the "Project loaded"
	// confirmation. Missing media never blocks opening. openProjectAt() is quiet.
	void applyProjectJson(const QJsonObject &root, const QString &path, bool quiet,
			      bool showSuccess = true);
	void clearProjectMedia();
	int addMissingProjectSource(const QJsonObject &source, const QString &path);
	// Waveform peaks for many files at once, on every core. See the .cpp:
	// loadPeaks is a pure function of its path, so the calls are independent.
	static QHash<QString, QVector<float>> decodePeaks(const QStringList &paths);
	void doAutosave();
	void revealProjectFolder();
	// A collapsible "▾ Title" section; returns the body to fill in.
	QWidget *addSection(QVBoxLayout *into, const QString &title, bool expanded, const QString &help = {});
	// Wrap form rows and shrink drop-downs so every tab fits the panel's width.
	void fitInspectorToWidth();

	// ---- Per-clip transform scripting ----
	// The GUI-thread evaluator (the exporter makes its own on its worker). Script
	// files live beside the shaders, with the same //@param convention.
	std::unique_ptr<TransformEvaluator> scriptEval_;
	// The per-clip Script panel is gone -- scripts are components. These stay
	// null; the code that reads them guards, and the folder watcher below still
	// drives the hot reload the component loader needs.
	QListWidget *scriptList_ = nullptr;
	QPushButton *addScriptBtn_ = nullptr;
	int scriptSel_ = -1;
	bool scriptOrderSyncPending_ = false;
	QWidget *scriptParamBox_ = nullptr;
	QLabel *scriptError_ = nullptr;
	QFileSystemWatcher *scriptWatch_ = nullptr;
	// Clip inspector: a picture clip and an audio clip need different controls,
	// so each group shows only for the kind of clip that has them.
	// Text style presets: a named TlText (style only — a preset never carries
	// the caption's words), stored as readable JSON beside the other user files.
	QComboBox *textPresetCombo_ = nullptr;
	QPushButton *textPresetDelete_ = nullptr;
	QStringList displayedTextPresetNames_;
	bool textPresetListReady_ = false;
	QString textPresetsPath() const;
	QMap<QString, TlText> loadTextPresets() const;
	void saveTextPresets(const QMap<QString, TlText> &presets) const;
	void refreshTextPresets();
	void applyTextPreset(const QString &key);
	void saveTextPresetFromSelection();
	void deleteSelectedTextPreset();
	void setCaptionAnimationMode(int mode);
	void setCaptionPopEnabled(bool enabled);
	void pickCaptionHighlightColor();
	QComboBox *captionAnimationCombo_ = nullptr;
	QCheckBox *captionPopCheck_ = nullptr;
	QPushButton *captionHighlightColor_ = nullptr;

	QWidget *videoClipBox_ = nullptr;
	QWidget *audioClipBox_ = nullptr;
	ParamSlider *clipVolSlider_ = nullptr;
	QSpinBox *clipFadeInSpin_ = nullptr;
	QSpinBox *clipFadeOutSpin_ = nullptr;
	QComboBox *clipFadeInCurve_ = nullptr;
	QComboBox *clipFadeOutCurve_ = nullptr;

	QString scriptsDir_;
	// Set whenever the timeline or the compiled set changes; makes the per-frame
	// "is every script compiled?" sweep run on change instead of every frame.
	bool scriptScanDirty_ = true;
	QHash<QString, QVector<ShaderParam>> scriptParamDefs_; // per script name
	// Which script scriptParamBox_ currently holds controls for, and handles on
	// those controls. Keeping them lets a refresh update values in place instead
	// of tearing the widgets down — which otherwise happens under the user's
	// cursor mid-drag, and once per mouse-move while reframing in the preview.
	QString scriptParamsBuiltFor_; // "<row>/<script name>"
	QHash<QString, QSlider *> scriptParamSliders_;
	QHash<QString, QLabel *> scriptParamValues_;
	QHash<QString, QCheckBox *> scriptParamChecks_;
	QString scriptsDirPath(); // ensure + seed the folder
	// Custom components: the user's folder, and re-registering what is in it.
	QString componentsDirPath(); // ensure + seed the folder
	void reloadComponentsFromDisk();
	QString componentsDir_;
	QFileSystemWatcher *componentWatch_ = nullptr;
	QStringList componentErrors_; // why a user's component would not load
	int componentCount_ = 0;
	ComponentPanel *componentPanel_ = nullptr;
	void syncComponentPanel();
	// What the Inspector should show for the current selection: the components
	// every selected clip has, and which of their values they disagree about.
	ComponentPanel::View buildComponentView() const;
	// Apply an edit to the matching component on EVERY selected clip, as one
	// undo step.
	void editSharedComponent(const QString &typeId, int ordinal,
				 const std::function<void(ComponentInstance &)> &fn);
	void afterComponentEdit();
	void saveComponentPreset(const QString &typeId, int ordinal);
	void applyComponentPreset(const QString &presetId, const QString &typeId = QString(), int ordinal = -1);
	void deleteComponentPreset(const QString &presetId);
	// A component's own time for the clip it is on. Keys are clip-relative, and
	// with several clips selected each has its own offset.
	qint64 componentEditTimeFor(const ComponentInstance &ci) const;
	ComponentInstance componentClipboard_;
	bool componentClipboardValid_ = false;
	QStringList availableScripts();
	void refreshScriptList(); // selected clip's stack -> the list widget
	bool ensureScriptCompiled(const QString &name, QString *err); // compile into scriptEval_
	void addScriptToClip(const QString &name);   // append to the selected clip's stack
	void removeScriptFromClip(int index);
	void applyScriptOrderFromList();             // after a drag: list order -> clip
	void rebuildScriptParams();        // controls for the selected stack entry
	void reloadScriptsFromDisk();      // live reload: recompile + repaint

	void buildClipInspector(QVBoxLayout *into);

	// Transition Inspector: shown when a clip OVERLAP is selected.
	void buildTransitionInspector(QVBoxLayout *into);
	void syncTransitionInspector();
	void editSelectedTransition(const std::function<void(TlTransition &)> &fn);
	QWidget *trBox_ = nullptr;
	QLabel *trInfo_ = nullptr;
	QComboBox *trType_ = nullptr;
	QComboBox *trEaseOut_ = nullptr;
	QComboBox *trEaseIn_ = nullptr;
	QCheckBox *trReverse_ = nullptr;
	QCheckBox *trEnabled_ = nullptr;
	QDoubleSpinBox *trSoftness_ = nullptr;
	QPushButton *trRemove_ = nullptr;
	bool syncingTr_ = false;

	// Inverse Selection (Spotlight). One panel, two possible subjects: the
	// project-wide spec that dims the whole composition for its whole length,
	// or — when an Inverse Selection effect clip is selected — that clip's own
	// areas, which last only as long as the clip and cover only the tracks
	// under it. Which one is in play is decided in exactly one place,
	// spotTargetIsClip(), so the panel, the preview handles and the writes can
	// never end up pointed at different objects.
	void buildSpotlightInspector(QVBoxLayout *into);
	void syncSpotlightInspector();
	bool spotTargetIsClip() const;
	const SpotlightSpec &spotTarget() const;
	void editSpotlight(const std::function<void(SpotlightSpec &)> &fn);
	void editSpotlight(const std::function<void(SpotlightSpec &)> &fn, bool commit);
	// A mask was dragged in the preview: write the pose (as a keyframe when the
	// mask is animated, otherwise as its resting pose).
	void onSpotlightPoseDragged(int index, const SpotPose &pose);
	int selectedMaskRow() const;
	QWidget *spotBox_ = nullptr;
	QCheckBox *spotOn_ = nullptr;
	QCheckBox *spotInvert_ = nullptr;
	QListWidget *spotList_ = nullptr;
	QComboBox *spotShape_ = nullptr;
	QComboBox *spotPreset_ = nullptr;
	QDoubleSpinBox *spotDim_ = nullptr;
	QDoubleSpinBox *spotBlur_ = nullptr;
	QPushButton *spotColor_ = nullptr;
	QDoubleSpinBox *spotX_ = nullptr;
	QDoubleSpinBox *spotY_ = nullptr;
	QDoubleSpinBox *spotW_ = nullptr;
	QDoubleSpinBox *spotH_ = nullptr;
	QDoubleSpinBox *spotRot_ = nullptr;
	QDoubleSpinBox *spotRadius_ = nullptr;
	QWidget *spotMaskBox_ = nullptr;
	KeyList *spotKeys_ = nullptr;  // the selected mask's pose keys
	bool syncingSpot_ = false;
	void syncClipInspector();                       // selected clip -> controls
	void editSelectedClip(const std::function<void(TlClip &)> &fn); // controls -> clip
	// A Text-section style edit: every selected text clip at once when several
	// are selected (their words untouched), else what editSelectedClip does.
	void editTextStyle(const std::function<void(TlClip &)> &fn);
	void addRandomTextClip();                       // the same, with several texts to export
	void addTextClip();                             // new text clip at the playhead
	void addKeyframeAtPlayhead();
	void removeKeyframeAtPlayhead();
	void stepKeyframe(int dir); // move the playhead to the prev/next keyframe

	// ---- The shaders folder ----
	// There is no project-level effect chain any more: a shader is a component,
	// so it lives on a clip and runs inside the compositor the preview and the
	// exporter already share. What survives is the folder -- the component loader
	// scans it, and it is still seeded with the bundled examples.
	QPushButton *effectsBtn_ = nullptr;         // toolbar toggle (opens the Inspector)
	QFileSystemWatcher *shaderWatch_ = nullptr; // hot-reload the .frag files
	QString shadersDir_;                        // the user-writable shaders folder
	bool effectsRebuilding_ = false;
	QString shadersDirPath();                   // ensure + return the folder (seeds examples)
	void setPreviewFrame(const QImage &img, qint64 ms); // stash + show
	void refreshPreviewFrame();                 // re-show the stashed frame
	QImage lastPreviewRaw_;                     // last decoded (unfiltered) preview frame
	qint64 lastPreviewMs_ = 0;

	QPushButton *playBtn_ = nullptr;
	QPushButton *undoBtn_ = nullptr;
	QPushButton *redoBtn_ = nullptr;

	// Every button in the editor shares a Dev-tunable height. Collected once at
	// construction (before the Developer Panel exists) so its own buttons are
	// never resized.
	QList<QPushButton *> uiButtons_;
	// Apply the Dev-tunable window chrome (button height, text sizes, speed
	// slider/value widths) live.
	void applyChrome(const struct EditorChromeParams &p);
	// Inspector sizing, live-tunable from the Dev panel.
	void applyInspectorParams(const struct EditorInspectorParams &p);
	void applyPanelParams(const struct EditorPanelParams &p);
	int panelConsoleFontPx_ = 0, panelPopupRows_ = 8, panelCardPad_ = 8, panelCardRadius_ = 6,
	    panelCardGap_ = 6, panelVoMargin_ = 14, panelVoSpacing_ = 8, panelVoBtnH_ = 32, panelChipGap_ = 3,
	    panelConsoleMinH_ = 180;
	EditorInspectorParams inspectorParams_;
	QList<QVBoxLayout *> insTabLayouts_;
	QVector<EditorSnapshot> history_;
	int histIndex_ = -1;    // current position in history_
	// The newest entry was recorded in this pass of the event loop. A
	// selection change in the same pass is the edit selecting what it made
	// (a paste, a split, a drop) and belongs to that edit's step; a user's
	// click never arrives in the same pass as the edit before it.
	bool histJustPushed_ = false;
	bool restoring_ = false; // guard: restoring must not schedule new snapshots
	QTimer *histTimer_ = nullptr;
	QSlider *speedSlider_ = nullptr;
	QDoubleSpinBox *speedSpin_ = nullptr; // editable numeric speed (text input)
	QLabel *speedLabel_ = nullptr;        // "(N cuts)" / "—" status next to it
	QLabel *speedCaption_ = nullptr;      // the "Speed" caption (hidden in Full editing)
	QPushButton *resetCropBtn_ = nullptr; // hides with the Crop toggle
	double speed_ = 1.0;

	TimelineOverview *overview_ = nullptr;
	QTimer *previewTimer_ = nullptr;
	qint64 pendingMs_ = -1;
	int pendingSource_ = -1; // source for the pending preview frame
	// The position the preview is currently trying to show. Kept because a
	// frame arriving from the decode thread has to re-render THAT position,
	// which by then is no longer "pending" -- it was consumed when the
	// stale-but-immediate version of it went up.
	qint64 shownMs_ = -1;
	int shownSource_ = -1;
	bool shownExact_ = true; // false while waiting on the real frame
	std::unique_ptr<PreviewDecoder> previewDecoder_;
	// Editing proxies: small, short-GOP stand-ins the PREVIEW decodes from when
	// a source is too heavy to scrub. Export always uses the original.
	std::unique_ptr<ProxyBuilder> proxyBuilder_;
	QHash<int, int> proxyProgress_; // sourceId -> percent, while building
	QSet<int> proxied_;             // sources now previewing from a proxy
	QSet<int> proxyPending_;        // proxy requested, filmstrip waiting on it
	QHash<int, QString> pendingPlaybackProxy_; // arrived while playing; applied on stop
	bool proxyStatusShown_ = false; // whether the info label is ours to clear

	// Looping playback. Simple Trim: the trimmed region at the global speed
	// (playAnchorMs_ = source ms at clock zero). Multi-Cut: the assembled output
	// (playAnchorMs_ = OUTPUT-time ms at clock zero; playSeg_ tracks the segment
	// currently being decoded so segment changes trigger one seek).
	// ---- Background power saving ----
	// Preview playback is the only thing in the editor that keeps working with no
	// input, so it is what costs battery while the user is in another app. On
	// losing application focus it pauses; on returning it resumes, but only if it
	// was us that paused it. Recording and exporting are never touched.
	void setPowerSaving(bool on);
	bool powerSaving_ = false;
	bool resumeOnFocus_ = false;
	bool powerSaveEnabled_ = true; // Dev panel: "Pause playback in the background"
	double speedStep_ = 0.2;       // Dev panel: what Up / Down add to a cut's speed

	// ---- Preview audio (Full editing) ----
	// The timeline is pre-mixed to one PCM buffer on a worker thread and played
	// through AudioPreview, which then acts as the playback clock. Mixing is
	// cached and only redone when something audible about the timeline changes.
	void startPreviewAudio(qint64 fromMs); // mix if needed, then play
	void invalidateAudioMix();             // an edit changed what it should sound like
	void onAudioMixReady();                // worker finished
	QString audioMixKey() const;           // what the cached mix was built from
	// Starts (or re-aims) the background mix for `key`. Does not play.
	void mixAudioFor(const QString &key);
	// Mixes ahead, shortly after the timeline settles, so Play finds the sound
	// ready instead of starting the picture alone and the sound seconds later.
	void schedulePremix();
	void premixAudio();
	QTimer *audioPremixTimer_ = nullptr;

	AudioPreview *audioPreview_ = nullptr;
	QPushButton *muteBtn_ = nullptr;
	std::thread audioMixThread_;
	std::atomic<bool> audioMixCancel_{false};
	std::atomic<bool> audioMixRunning_{false};
	std::vector<float> pendingMix_; // handed over on the GUI thread when done
	QString audioMixKeyBuilt_;      // key the current buffer was mixed from
	QString audioMixKeyWanted_;     // key the running/next mix is for
	bool audioMixValid_ = false;
	bool startAudioWhenReady_ = false;
	qint64 audioStartMs_ = 0;

	QTimer *playTimer_ = nullptr;
	bool playing_ = false;
	QElapsedTimer playClock_;
	qint64 playAnchorMs_ = 0;
	int playSeg_ = -1;
	int playSourceId_ = -1; // source of the segment currently being decoded

	ClipExporter *exporter_ = nullptr;
	std::thread exportThread_;
	ExportProgressDialog *progress_ = nullptr;
	QString outPath_;
	// Set by "Export this clip…" and consumed by the next onSave(), which is
	// what makes that menu item open the ORDINARY export window rather than a
	// second one that would have to be kept in step with it. Invalid = the
	// Export button, which offers the selection but does not assume it.
	TlSpan pendingExportSpan_;
	QVector<QPair<int, int>> pendingSeparateClips_;

	// ---- Voiceover (narration recorded over the video) ----
	VoiceoverTrack *voTrack_ = nullptr;
	AudioRecorder *voRecorder_ = nullptr;
	QComboBox *voDevice_ = nullptr;
	QPushButton *voRecordBtn_ = nullptr;
	QPushButton *voImportBtn_ = nullptr;
	LevelMeter *voMeter_ = nullptr;
	QCheckBox *voTalkAlong_ = nullptr; // play the video while capturing
	// The voiceover panel: one small tool window for both Multi-Cut and Full
	// editing, holding every recording setting (remembered across launches).
	QDialog *voPanel_ = nullptr;
	QPushButton *voOpenBtn_ = nullptr;     // Multi-Cut row: opens the panel
	QSpinBox *voCountdownSec_ = nullptr;   // 0 = start at once
	QComboBox *voStartAt_ = nullptr;       // playhead / start of the timeline
	QComboBox *voChannels_ = nullptr;      // mono / stereo
	QComboBox *voRate_ = nullptr;          // 48000 / 44100
	QCheckBox *voTimelineSound_ = nullptr; // hear the timeline while recording (headphones)
	QCheckBox *voStopAtEnd_ = nullptr;     // the take ends when playback reaches the end
	// "Windows audio" sources (SystemAudioCapture): cut the wait before the
	// video starts and after it ends.
	QCheckBox *voTrimSilence_ = nullptr;
	// Mic or Windows audio: what the format rows and the trim mean change with it.
	void syncVoiceoverSource();
	bool voPlayedAlong_ = false;           // this take started playback
	bool voMutedPreview_ = false;          // ...and muted the preview sound for it
	void buildVoiceoverPanel();
	void openVoiceoverPanel();
	void refreshVoiceoverDevices();
	void saveVoiceoverSettings();
	qint64 voiceoverStartMs() const;      // where a take starting now lands
	// The take being recorded, drawn live: a new "Voiceover" track (Full
	// editing) or a clip on the voiceover track (the other modes) that grows
	// as you speak, its waveform from the microphone's levels.
	QVector<float> voLivePeaks_;
	float voLiveMax_ = 0.f;
	qint64 voLiveBucketEnd_ = 0;
	QElapsedTimer voLiveTick_;
	QString voLiveTrackName_;
	QVector<VoiceoverClip> voClipsBefore_;
	static constexpr qint64 kLiveBucketMs = 40;
	void beginLiveTake();
	void updateLiveTake();
	int liveTakeTrack(const TimelineModel &m) const;
	QSlider *voOrigVol_ = nullptr;     // original-audio level at export
	QLabel *voOrigVolLabel_ = nullptr;
	QCheckBox *voDuck_ = nullptr;      // auto-duck original under narration
	QLabel *voStatus_ = nullptr;
	QTimer *voCountdownTimer_ = nullptr;
	int voCountdownLeft_ = 0;
	bool voRecording_ = false;
	qint64 voClipStartMs_ = 0; // output-time where the in-progress take begins
	QString voTempDir_;        // holds the session's WAV takes; removed on close
};

} // namespace harpia
