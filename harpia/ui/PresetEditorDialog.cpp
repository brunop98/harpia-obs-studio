#include "PresetEditorDialog.hpp"
#include "RecordingBitrateGuide.hpp"

#include "MousePreview.hpp"
#include "ShortcutConflictDialog.hpp"
#include "AudioPanel.hpp"
#include "SpotlightPreview.hpp"
#include "ZoomPreview.hpp"
#include "GuidesOverlay.hpp"
#include "ColorField.hpp"
#include "InfoHint.hpp"
#include "SystemSettingsWidget.hpp"
#ifdef HARPIA_HAVE_YTDLP
#include "../editor/ytdlp/YtDlpSettingsWidget.hpp"
#endif
#include "core/CaptureManager.hpp"
#include "core/EncoderFactory.hpp"
#include "core/WebcamRecorder.hpp"
#include "core/ModeCapabilities.hpp"   // one table of what each mode supports
#include "core/CompositionGuides.hpp"  // the guide kinds and their names
#include "core/ShortcutConflicts.hpp" // the no-duplicate-shortcuts rule
#include "core/SpotlightFx.hpp"     // SpotlightParams limits, shared with the overlay
#include "core/ZoomMode.hpp"      // ZoomParams::kMinPercent / kMaxPercent
#include "core/AudioManager.hpp" // AudioDevice
#include "core/AutoSplitSettings.hpp"
#include "model/FileNameTemplate.hpp"
#include "platform/CameraAccess.hpp"

#include <map>
#include <set>

#include <algorithm>
#include <cmath>

#include <QAbstractButton>
#include <QCheckBox>
#include <QColorDialog>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFontMetrics>
#include <QFont>
#include <QFrame>
#include <QGuiApplication>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QIntValidator>
#include <QKeySequenceEdit>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPushButton>
#include <QScreen>
#include <QSet>
#include <QScrollArea>
#include <QSettings>
#include <QSignalBlocker>
#include <QSlider>
#include <QPainter>
#include <QSpinBox>
#include <QTimer>
#include <QStackedWidget>
#include <QVBoxLayout>

namespace harpia {

namespace {

// Give ordinary screen-recording rates enough drag space while retaining the
// existing high-bitrate range. Zero is Auto; the numeric field keeps exact
// saved/custom values instead of rounding them to the slider's drag steps.
constexpr int kBitrateSliderSteps = 1000;

int bitrateAtSliderPosition(int position)
{
	if (position <= 0)
		return 0;
	const double kbps = 500.0 * std::pow(1000.0, (position - 1.0) / (kBitrateSliderSteps - 1));
	const int step = kbps < 20000 ? 100 : kbps < 100000 ? 500 : 1000;
	return std::clamp(int(std::lround(kbps / step)) * step, 500, 500000);
}

int sliderPositionForBitrate(int kbps)
{
	if (kbps <= 0)
		return 0;
	const double fraction = std::log(std::clamp(kbps, 500, 500000) / 500.0) / std::log(1000.0);
	return 1 + int(std::lround(fraction * (kBitrateSliderSteps - 1)));
}

const char *codecLabel(VideoCodec c)
{
	switch (c) {
	case VideoCodec::H264:
		return "H.264";
	case VideoCodec::HEVC:
		return "H.265 / HEVC";
	case VideoCodec::AV1:
		return "AV1";
	}
	return "H.264";
}

// Paint a color-swatch button with the given color. One line, because the
// swatch's look is the project's, not this dialog's -- see ui/ColorField.hpp.
void setButtonColor(QPushButton *b, const QColor &c)
{
	paintColorSwatch(b, c);
}

// Create an empty settings page: a scrollable widget whose inner QVBoxLayout is
// returned via `outLayout` for callers to fill with fields.
QWidget *makePage(QVBoxLayout *&outLayout)
{
	auto *inner = new QWidget;
	outLayout = new QVBoxLayout(inner);
	outLayout->setContentsMargins(4, 4, 12, 4);
	outLayout->setSpacing(4);

	auto *scroll = new QScrollArea;
	scroll->setWidgetResizable(true);
	scroll->setFrameShape(QFrame::NoFrame);
	scroll->setWidget(inner);
	return scroll;
}

// A titled setting: bold label, one short gray line, then the control.
//
// Returned as a single widget so a caller can hide the whole setting -- label,
// description and control together -- with one call. That is what dependsOn()
// below is built on; hiding only the control would leave a heading over an
// empty space.
//
// The gap below the setting is the row's own bottom margin rather than spacing
// added to the page, because spacing added to the page stays behind when the
// row is hidden and the page ends up full of holes.
QWidget *addField(QVBoxLayout *v, const QString &title, const QString &desc, QWidget *control)
{
	auto *row = new QWidget;
	auto *rv = new QVBoxLayout(row);
	rv->setContentsMargins(0, 0, 0, 12);
	rv->setSpacing(4);
	// The title with, when there is one, a small info mark whose tooltip is
	// the description that used to sit as a paragraph under it.
	auto *th = new QHBoxLayout;
	th->setContentsMargins(0, 0, 0, 0);
	th->setSpacing(2);
	auto *t = new QLabel(QStringLiteral("<b>%1</b>").arg(title));
	th->addWidget(t);
	if (!desc.isEmpty()) {
		th->addWidget(infoHint(desc));
		control->setToolTip(control->toolTip().isEmpty() ? desc : control->toolTip());
	}
	th->addStretch(1);
	rv->addLayout(th);
	rv->addWidget(control);
	v->addWidget(row);
	return row;
}

// A slider with its live value spelled out beside it. A bare slider makes the
// user guess what "somewhere past the middle" means, and these settings (a
// padding percentage, a duration in ms) have numbers worth reading.
QWidget *makeSliderRow(QWidget *parent, QSlider *&slider, int min, int max, int value,
		       const QString &suffix, int step = 1)
{
	slider = new QSlider(Qt::Horizontal, parent);
	slider->setRange(min, max);
	slider->setSingleStep(step);
	slider->setPageStep(step * 5);
	slider->setValue(std::clamp(value, min, max));
	auto *row = new QWidget(parent);
	auto *lay = new QHBoxLayout(row);
	lay->setContentsMargins(0, 0, 0, 0);
	lay->setSpacing(8);
	auto *label = new QLabel(QStringLiteral("%1%2").arg(slider->value()).arg(suffix), parent);
	label->setMinimumWidth(48);
	QObject::connect(slider, &QSlider::valueChanged, label, [label, suffix](int val) {
		label->setText(QStringLiteral("%1%2").arg(val).arg(suffix));
	});
	lay->addWidget(slider, 1);
	lay->addWidget(label);
	return row;
}

// A color setting on one compact row: [ bold title ]  [ small swatch ].
// Keeps the swatch small (not full-width) and aligns swatches across fields.
QWidget *addColorField(QVBoxLayout *v, const QString &title, QPushButton *swatch)
{
	auto *row = new QWidget;
	auto *h = new QHBoxLayout(row);
	h->setContentsMargins(0, 0, 0, 8);
	h->setSpacing(10);
	auto *t = new QLabel(QStringLiteral("<b>%1</b>").arg(title));
	t->setMinimumWidth(130); // aligns the three swatches on the Mouse page
	swatch->setFixedWidth(130);
	h->addWidget(t);
	h->addWidget(swatch);
	h->addStretch(1);
	v->addWidget(row);
	return row;
}

// A checkbox setting: the checkbox is its own label; the description sits beneath.
QWidget *addCheck(QVBoxLayout *v, QCheckBox *check, const QString &desc)
{
	auto *row = new QWidget;
	auto *rv = new QVBoxLayout(row);
	rv->setContentsMargins(0, 0, 0, 12);
	rv->setSpacing(4);
	auto *ch = new QHBoxLayout;
	ch->setContentsMargins(0, 0, 0, 0);
	ch->setSpacing(2);
	ch->addWidget(check);
	if (!desc.isEmpty()) {
		ch->addWidget(infoHint(desc));
		if (check->toolTip().isEmpty())
			check->setToolTip(desc);
	}
	ch->addStretch(1);
	rv->addLayout(ch);
	v->addWidget(row);
	return row;
}

// Settings that only mean something while `parent` is ticked: hidden while it
// is not, rather than greyed.
//
// Greying was the old behaviour and the argument for it was that a greyed
// setting can still be read before you decide to turn the feature on. In
// practice it made every page look like a wall of dead controls -- the Zoom
// page is six sliders and a shortcut, all inert, under one checkbox. Hiding
// them means the page is the size of what it currently does.
void dependsOn(QCheckBox *parent, const QVector<QWidget *> &rows)
{
	const auto apply = [parent, rows]() {
		const bool on = parent->isChecked();
		for (QWidget *row : rows)
			if (row)
				row->setVisible(on);
	};
	QObject::connect(parent, &QCheckBox::toggled, parent, apply);
	apply();
}

// Wrap a control + trailing "Browse…" button into a single row widget.
QWidget *folderRowWidget(QLineEdit *edit, QPushButton *browse)
{
	auto *w = new QWidget;
	auto *h = new QHBoxLayout(w);
	h->setContentsMargins(0, 0, 0, 0);
	h->addWidget(edit, 1);
	h->addWidget(browse);
	return w;
}

} // namespace

PresetEditorDialog::PresetEditorDialog(const Preset &preset, AudioManager &audio, QWidget *parent)
	: QDialog(parent), result_(preset), original_(preset)
{
	setWindowTitle(QStringLiteral("Preset Settings"));
	setModal(true);

	// ---- Header: preset name (applies to every page) --------------------
	nameEdit_ = new QLineEdit(QString::fromStdString(preset.name), this);
	nameEdit_->setPlaceholderText(QStringLiteral("Preset name"));
	QFont nameFont = nameEdit_->font();
	nameFont.setPointSize(nameFont.pointSize() + 2);
	nameEdit_->setFont(nameFont);

	auto *header = new QVBoxLayout;
	auto *nameCaption = new QLabel(QStringLiteral("<b>Preset Name</b>"), this);
	header->addWidget(nameCaption);
	header->addWidget(nameEdit_);

	// ---- Left navigation + stacked pages --------------------------------
	nav_ = new QListWidget(this);
	nav_->setFixedWidth(150);
	nav_->setSpacing(2);
	auto *stack = new QStackedWidget(this);

	// Pages are collected first and added at the end, because whether a page
	// belongs in this dialog depends on what the preset records: an Audio Only
	// preset has no picture, so Video, Mouse, Spotlight, Zoom, Webcam and
	// Advanced are settings it can never use. They were fully editable before,
	// and everything set in them was silently ignored at record time.
	//
	// The capability table answers each one, so the dialog and the recorder
	// cannot disagree about which of them apply.
	mode_ = recordModeFromInt(preset.captureMode);
	QVector<QPair<QString, QWidget *>> pages;
	auto addPage = [&pages](const QString &title, QWidget *page) {
		pages.append({title, page});
	};

	QVBoxLayout *v = nullptr; // filled per page by makePage()

	// ===== Recording (everything about how a take begins and ends) =====
	// This was two pages. "General" held a static note about resolution and the
	// idle auto-pause; both are behaviours around recording, and a page with
	// one setting on it is a page you have to visit to find out it is empty.
	QWidget *recordingPage = makePage(v);
	// The display to record is chosen on the main window (next to Capture),
	// not per preset.
	auto *resNote = infoHint(
		QStringLiteral("The whole display, or the chosen region, at native resolution."), this);
	resNote->setWordWrap(false);
	resNote->setStyleSheet(QStringLiteral("color:#8a8f98;"));
	addField(v, QStringLiteral("Resolution"), QString(), resNote);

	countdownCombo_ = new QComboBox(this);
	countdownCombo_->addItem(QStringLiteral("Disabled"), 0);
	for (int s = 1; s <= 10; ++s)
		countdownCombo_->addItem(QStringLiteral("%1 second%2").arg(s).arg(s == 1 ? "" : "s"), s);
	{
		int ci = countdownCombo_->findData(preset.countdownSeconds);
		countdownCombo_->setCurrentIndex(ci >= 0 ? ci : 0);
	}
	// The main window has this too, and neither used to mention the other, so
	// the same setting in two places read as two settings that disagreed.
	addField(v, QStringLiteral("Countdown before recording"),
		 QStringLiteral("A countdown first, never recorded. Also on the main window."),
		 countdownCombo_);

	idleSpin_ = new QSpinBox(this);
	idleSpin_->setRange(0, 3600);
	idleSpin_->setSuffix(QStringLiteral(" s"));
	idleSpin_->setSpecialValueText(QStringLiteral("Disabled"));
	idleSpin_->setValue(preset.idleTimeoutSeconds);
	addField(v, QStringLiteral("Auto-pause after idle"),
		 QStringLiteral("Pauses after this long with no input. Also on the main window."),
		 idleSpin_);

	minLengthSpin_ = new QSpinBox(this);
	minLengthSpin_->setRange(0, 3600);
	minLengthSpin_->setSuffix(QStringLiteral(" s"));
	minLengthSpin_->setSpecialValueText(QStringLiteral("Disabled"));
	minLengthSpin_->setValue(preset.minRecordingSeconds);
	addField(v, QStringLiteral("Minimum recording length"),
		 QStringLiteral("Shorter recordings ask before saving. Catches accidental clips."),
		 minLengthSpin_);

	autoSplitCheck_ = new QCheckBox(QStringLiteral("Auto split the recording file"), this);
	autoSplitCheck_->setObjectName(QStringLiteral("autoSplitEnabled"));
	autoSplitCheck_->setChecked(preset.autoSplit);
	addCheck(v, autoSplitCheck_, QStringLiteral(
		"Continue recording in a new file when the selected limit is reached. Saved with this profile."));
	autoSplitOptions_ = new QWidget(this);
	auto *splitLayout = new QVBoxLayout(autoSplitOptions_);
	splitLayout->setContentsMargins(20, 0, 0, 0);
	splitLayout->setSpacing(0);
	autoSplitModeCombo_ = new QComboBox(this);
	autoSplitModeCombo_->setObjectName(QStringLiteral("autoSplitMode"));
	autoSplitModeCombo_->addItems({QStringLiteral("Recording time"), QStringLiteral("File size")});
	autoSplitModeCombo_->setCurrentIndex(preset.autoSplitMode == 1 ? 1 : 0);
	addField(splitLayout, QStringLiteral("Split by"), QString(), autoSplitModeCombo_);
	autoSplitMinutesSpin_ = new QSpinBox(this);
	autoSplitMinutesSpin_->setObjectName(QStringLiteral("autoSplitMinutes"));
	autoSplitMinutesSpin_->setRange(1, auto_split_settings::maxMinutes);
	autoSplitMinutesSpin_->setSuffix(QStringLiteral(" minutes"));
	autoSplitMinutesSpin_->setValue(preset.autoSplitMinutes);
	autoSplitMinutesRow_ = addField(splitLayout, QStringLiteral("Recording time per part"),
		QStringLiteral("Recorded minutes per part. Paused time is excluded."), autoSplitMinutesSpin_);
	autoSplitSizeSpin_ = new QSpinBox(this);
	autoSplitSizeSpin_->setObjectName(QStringLiteral("autoSplitSizeMB"));
	autoSplitSizeSpin_->setRange(1, auto_split_settings::maxSizeMB);
	autoSplitSizeSpin_->setSuffix(QStringLiteral(" MB"));
	autoSplitSizeSpin_->setValue(preset.autoSplitSizeMB);
	autoSplitSizeRow_ = addField(splitLayout, QStringLiteral("File size per part"),
		QStringLiteral("Approximate size per part. 1 MB here is 1,048,576 bytes."), autoSplitSizeSpin_);
	v->addWidget(autoSplitOptions_);
	autoSplitHelp_ = new QLabel(this);
	autoSplitHelp_->setObjectName(QStringLiteral("autoSplitHelp"));
	autoSplitHelp_->setWordWrap(true);
	v->addWidget(autoSplitHelp_);
	v->addSpacing(12);
	connect(autoSplitCheck_, &QCheckBox::toggled, this, &PresetEditorDialog::syncAutoSplitControls);
	connect(autoSplitModeCombo_, &QComboBox::currentIndexChanged, this,
		&PresetEditorDialog::syncAutoSplitControls);
	syncAutoSplitControls();

	// Focus auto-pause now lives on the main window's "Record only one
	// application" toggle (pick the app there and it pauses when that app isn't
	// focused). The old per-preset checkbox was redundant, so it's removed here.

	borderCheck_ = new QCheckBox(QStringLiteral("Show border around recorded screen"), this);
	borderCheck_->setChecked(preset.showScreenBorder);
	QWidget *borderCheckRow =
		addCheck(v, borderCheck_,
			 QStringLiteral("Outlines the recorded monitor. Kept out of the video."));

	borderColor_ = QColor(QString::fromStdString(preset.screenBorderColor));
	if (!borderColor_.isValid())
		borderColor_ = QColor(0xe5, 0x48, 0x4d);
	borderColorBtn_ = new QPushButton(this);
	setButtonColor(borderColorBtn_, borderColor_);
	connect(borderColorBtn_, &QPushButton::clicked, this,
		[this]() { pickColor(borderColor_, borderColorBtn_); });
	QWidget *borderColorRow = addColorField(v, QStringLiteral("Border color"), borderColorBtn_);

	borderThicknessSpin_ = new QSpinBox(this);
	borderThicknessSpin_->setRange(1, 10);
	borderThicknessSpin_->setSuffix(QStringLiteral(" px"));
	borderThicknessSpin_->setValue(preset.screenBorderThickness > 0 ? preset.screenBorderThickness : 4);
	QWidget *borderThickRow =
		addField(v, QStringLiteral("Border thickness"), QString(), borderThicknessSpin_);
	dependsOn(borderCheck_, {borderColorRow, borderThickRow});
	// The border is drawn around a whole display, so it means nothing when the
	// recording is a region -- and nothing at all with no picture.
	if (!modeSupportsScreenBorder(mode_)) {
		borderCheckRow->hide();
		borderColorRow->hide();
		borderThickRow->hide();
	}

	regionHandleCheck_ = new QCheckBox(QStringLiteral("Show a drag handle on the capture region"), this);
	regionHandleCheck_->setChecked(preset.regionMoveHandle);
	QWidget *regionHandleRow =
		addCheck(v, regionHandleCheck_,
			 QStringLiteral("A grab tab above the frame. Drag it to move the region."));
	if (!modeUsesRegion(mode_))
		regionHandleRow->hide();

	v->addStretch(1);
	addPage(QStringLiteral("Recording"), recordingPage);

	// ===== Guides =====
	// Composition guides over the recorded area, like a phone camera's grid.
	// Nothing here depends on the checkbox: it is the same switch as the main
	// window's and the shortcut's, flipped mid-session far more often than the
	// look is changed, so the look stays editable while they are off.
	QWidget *guidesPage = makePage(v);
	guidesCheck_ = new QCheckBox(QStringLiteral("Show composition guides"), this);
	guidesCheck_->setChecked(preset.showGuides);
	addCheck(v, guidesCheck_,
		 QStringLiteral("Lines over the recorded area to help frame the shot. On your screen "
				"only, never in the video. Also on the main window."));
	{
		auto *box = new QWidget(this);
		auto *h = new QHBoxLayout(box);
		h->setContentsMargins(0, 0, 0, 0);
		h->setSpacing(16);
		auto *grid = new QGridLayout;
		grid->setContentsMargins(0, 0, 0, 0);
		grid->setHorizontalSpacing(14);
		grid->setVerticalSpacing(6);
		for (int i = 0; i < kGuideKindCount; ++i) {
			const GuideKindInfo &k = guideKindInfo()[i];
			auto *c = new QCheckBox(QString::fromUtf8(k.label), box);
			c->setToolTip(QString::fromUtf8(k.tip));
			c->setChecked((preset.guideKinds & k.kind) != 0);
			connect(c, &QCheckBox::toggled, this, &PresetEditorDialog::syncGuidesPreview);
			grid->addWidget(c, i / 2, i % 2);
			guideKindChecks_.append(c);
		}
		h->addLayout(grid);
		guidesPreview_ = new GuidesPreview(box);
		guidesPreview_->setToolTip(QStringLiteral("How the guides will look over a 16:9 recording."));
		h->addWidget(guidesPreview_, 0, Qt::AlignTop);
		h->addStretch(1);
		addField(v, QStringLiteral("Guides"),
			 QStringLiteral("Tick any mix. Hover one to see what it is for."), box);
	}
	guideColor_ = QColor(QString::fromStdString(preset.guideColor));
	if (!guideColor_.isValid())
		guideColor_ = QColor(255, 255, 255);
	guideColorBtn_ = new QPushButton(this);
	setButtonColor(guideColorBtn_, guideColor_);
	connect(guideColorBtn_, &QPushButton::clicked, this,
		[this]() { pickColor(guideColor_, guideColorBtn_); });
	addColorField(v, QStringLiteral("Line color"), guideColorBtn_);
	{
		QSlider *opacity = nullptr;
		QWidget *opacityRow = makeSliderRow(this, opacity, 10, 100, preset.guideOpacityPct,
						    QStringLiteral("%"), 5);
		guideOpacitySlider_ = opacity;
		connect(opacity, &QSlider::valueChanged, this, &PresetEditorDialog::syncGuidesPreview);
		addField(v, QStringLiteral("Line opacity"),
			 QStringLiteral("Fainter lines get in the way less; stronger ones read over busy scenes."),
			 opacityRow);
	}
	guideThicknessSpin_ = new QSpinBox(this);
	guideThicknessSpin_->setRange(1, 5);
	guideThicknessSpin_->setSuffix(QStringLiteral(" px"));
	guideThicknessSpin_->setValue(std::clamp(preset.guideThickness, 1, 5));
	connect(guideThicknessSpin_, &QSpinBox::valueChanged, this, &PresetEditorDialog::syncGuidesPreview);
	addField(v, QStringLiteral("Line thickness"), QString(), guideThicknessSpin_);
	guidesShortcutEdit_ =
		new QKeySequenceEdit(QKeySequence(QString::fromStdString(preset.guidesShortcut)), this);
#if QT_VERSION >= QT_VERSION_CHECK(6, 5, 0)
	guidesShortcutEdit_->setMaximumSequenceLength(1);
#endif
	addField(v, QStringLiteral("Guides shortcut"),
		 QStringLiteral("Shows and hides the guides from anywhere, even inside a game. Works "
				"system-wide."),
		 guidesShortcutEdit_);
	if (!GuidesOverlay::systemCanHideFromCapture()) {
		auto *note = new QLabel(QStringLiteral("This system can't keep windows out of a screen "
						       "recording (that needs Windows 10 version 2004 or "
						       "newer), so the guides hide while recording."),
					this);
		note->setWordWrap(true);
		note->setStyleSheet(QStringLiteral("color:#8a8f98;"));
		v->addWidget(note);
	}
	syncGuidesPreview();
	v->addStretch(1);
	addPage(QStringLiteral("Guides"), guidesPage);

	// ===== Video =====
	QWidget *videoPage = makePage(v);
	formatCombo_ = new QComboBox(this);
	formatCombo_->addItem(QStringLiteral("MP4"), int(RecordingFormat::MP4));
	formatCombo_->addItem(QStringLiteral("MKV"), int(RecordingFormat::MKV));
	formatCombo_->addItem(QStringLiteral("MOV"), int(RecordingFormat::MOV));
	formatCombo_->addItem(QStringLiteral("AVI"), int(RecordingFormat::AVI));
	formatCombo_->addItem(QStringLiteral("GIF"), int(RecordingFormat::GIF));
	formatCombo_->setCurrentIndex(formatCombo_->findData(int(preset.format)));
	addField(v, QStringLiteral("Format"),
		 QStringLiteral("MP4 plays everywhere. MKV survives crashes. GIF is short and silent."),
		 formatCombo_);

	codecCombo_ = new QComboBox(this);
	for (VideoCodec c : EncoderFactory::availableCodecs(/*gpuOnly=*/false))
		codecCombo_->addItem(QString::fromUtf8(codecLabel(c)), int(c));
	int codecIdx = codecCombo_->findData(int(preset.codec));
	if (codecIdx < 0) {
		// Keep a saved codec this machine can't encode right now visible and
		// selected — falling back to index 0 would silently overwrite the
		// preset's stored choice as soon as the dialog is saved.
		codecCombo_->addItem(QString::fromUtf8(codecLabel(preset.codec)) +
					     QStringLiteral(" (not available on this PC)"),
				     int(preset.codec));
		codecIdx = codecCombo_->count() - 1;
	}
	codecCombo_->setCurrentIndex(codecIdx);
	codecRow_ = addField(
		v, QStringLiteral("Codec"),
		QStringLiteral("H.264 is widely supported. HEVC/AV1 can match quality at a lower bitrate, but need compatible players."),
		codecCombo_);

	fpsCombo_ = new QComboBox(this);
	fpsCombo_->setEditable(true);
	fpsCombo_->setValidator(new QIntValidator(1, 240, fpsCombo_));
	for (int val : {24, 30, 60, 120})
		fpsCombo_->addItem(QString::number(val));
	fpsCombo_->setCurrentText(QString::number(preset.fps));
	addField(v, QStringLiteral("Frame rate (fps)"),
		 QStringLiteral("30 suits most screen capture. 60 is smoother, but may need a higher bitrate for similar quality."),
		 fpsCombo_);

	validationLabel_ = new QLabel(this);
	validationLabel_->setWordWrap(true);
	validationLabel_->setStyleSheet(QStringLiteral("color:#d29922;"));
	v->addWidget(validationLabel_);
	v->addStretch(1);
	addPage(QStringLiteral("Video"), videoPage);

	// ===== Audio =====
	QWidget *audioPage = makePage(v);
	// Visible only while the format is GIF, which has no audio track at all --
	// otherwise this page is a set of live-looking controls that do nothing.
	audioGifNote_ =
		new QLabel(QStringLiteral("GIF has no audio track. These settings apply elsewhere."), this);
	audioGifNote_->setWordWrap(true);
	audioGifNote_->setStyleSheet(QStringLiteral("color:#d29922;"));
	audioGifNote_->setVisible(false);
	v->addWidget(audioGifNote_);
	// The main window's audio panel, not a second implementation of it. It
	// carries the volume sliders the preset already stored but had nowhere to
	// edit, and live level bars -- which is the only way to answer "is this the
	// right microphone?" without recording something first.
	//
	// It drives the live capture as you tick things, exactly as it does on the
	// main window. The caller re-asserts the active preset's audio afterwards,
	// so Cancel puts the sound back the way it was.
	audioSection_ = new QWidget(this);
	auto *audioLayout = new QVBoxLayout(audioSection_);
	audioLayout->setContentsMargins(0, 0, 0, 12);
	audioLayout->setSpacing(6);
	audioPanel_ = new AudioPanel(audio, audioSection_);
	audioPanel_->load(preset.recordDesktopAudio, preset.micDeviceIds, preset.desktopVolume,
			  preset.micVolumes);
	audioLayout->addWidget(audioPanel_);

	auto *rescanBtn = new QPushButton(QStringLiteral("Rescan devices"), this);
	rescanBtn->setToolTip(QStringLiteral("Look for microphones plugged in since this opened."));
	connect(rescanBtn, &QPushButton::clicked, this, [this]() { audioPanel_->rescanDevices(); });
	auto *rescanRow = new QHBoxLayout;
	rescanRow->setContentsMargins(0, 0, 0, 0);
	rescanRow->addWidget(rescanBtn);
	rescanRow->addStretch(1);
	audioLayout->addLayout(rescanRow);
	v->addWidget(audioSection_);

	// The bars only move while something is polling them.
	auto *meterTimer = new QTimer(this);
	meterTimer->setInterval(100);
	connect(meterTimer, &QTimer::timeout, audioPanel_, &AudioPanel::updateMeters);
	meterTimer->start();

	audioBitrateCombo_ = new QComboBox(this);
	for (int kbps : {96, 128, 160, 192, 256, 320})
		audioBitrateCombo_->addItem(QStringLiteral("%1 kbps").arg(kbps), kbps);
	{
		const int saved = preset.audioBitrateKbps > 0 ? preset.audioBitrateKbps : 160;
		int bi = audioBitrateCombo_->findData(saved);
		if (bi < 0) {
			audioBitrateCombo_->addItem(QStringLiteral("%1 kbps").arg(saved), saved);
			bi = audioBitrateCombo_->count() - 1;
		}
		audioBitrateCombo_->setCurrentIndex(bi);
	}
	audioBitrateRow_ = addField(v, QStringLiteral("Audio quality"),
				    QStringLiteral("160 kbps is transparent for voice. Go higher for music."),
				    audioBitrateCombo_);

	v->addStretch(1);
	addPage(QStringLiteral("Audio"), audioPage);

	// ===== Output =====
	QWidget *outputPage = makePage(v);
	folderEdit_ = new QLineEdit(QString::fromStdString(preset.outputFolder), this);
	folderEdit_->setPlaceholderText(QStringLiteral("Choose a folder for recordings…"));
	auto *browse = new QPushButton(QStringLiteral("Browse…"), this);
	connect(browse, &QPushButton::clicked, this, &PresetEditorDialog::browseFolder);
	addField(v, QStringLiteral("Output folder"),
		 QStringLiteral("Where finished recordings are saved."),
		 folderRowWidget(folderEdit_, browse));

	templateEdit_ = new QLineEdit(QString::fromStdString(preset.filenameTemplate), this);
	templateEdit_->setPlaceholderText(
		QStringLiteral("Recording_{Year}-{Month}-{Day}_{Hour}-{Minute}-{Second}"));
	addField(v, QStringLiteral("Filename template"),
		 QStringLiteral("Names each file. Click a token to insert it."),
		 templateEdit_);

	// Quick-insert token buttons — no need to remember token names.
	struct Tok {
		const char *label;
		const char *token;
	};
	const Tok toks[] = {
		{"Year", "{Year}"},         {"Month", "{Month}"},   {"Month (Jul)", "{MonthShort}"},
		{"Month (July)", "{MonthLong}"}, {"Day", "{Day}"},  {"Hour", "{Hour}"},
		{"Minute", "{Minute}"},     {"Second", "{Second}"}, {"Counter", "{Counter}"},
		{"Preset", "{Preset}"},     {"Resolution", "{Resolution}"}, {"FPS", "{FPS}"},
		{"Codec", "{Codec}"},       {"Random", "{Random}"},
	};
	auto *tokGridHost = new QWidget(this);
	auto *tokGrid = new QGridLayout(tokGridHost);
	tokGrid->setContentsMargins(0, 0, 0, 0);
	tokGrid->setSpacing(4);
	int col = 0, rowN = 0;
	for (const Tok &t : toks) {
		auto *b = new QPushButton(QString::fromUtf8(t.label), this);
		b->setToolTip(QString::fromUtf8(t.token));
		const QString token = QString::fromUtf8(t.token);
		connect(b, &QPushButton::clicked, this, [this, token]() {
			templateEdit_->insert(token); // inserts at the cursor
			templateEdit_->setFocus();
			updateFilenamePreview();
		});
		tokGrid->addWidget(b, rowN, col);
		if (++col == 4) {
			col = 0;
			++rowN;
		}
	}
	v->addWidget(tokGridHost);
	v->addSpacing(8);

	templatePreview_ = new QLabel(this);
	templatePreview_->setWordWrap(true);
	templatePreview_->setStyleSheet(QStringLiteral("color:#8a8f98;"));
	v->addWidget(templatePreview_);

	driveLinkEdit_ = new QLineEdit(QString::fromStdString(preset.googleDriveLink), this);
	driveLinkEdit_->setPlaceholderText(QStringLiteral("https://drive.google.com/…"));
	addField(v, QStringLiteral("Google Drive share link"),
		 QStringLiteral("Optional. Adds a Drive shortcut to the main window."),
		 driveLinkEdit_);

	connect(templateEdit_, &QLineEdit::textChanged, this, &PresetEditorDialog::updateFilenamePreview);
	connect(nameEdit_, &QLineEdit::textChanged, this, &PresetEditorDialog::updateFilenamePreview);
	connect(fpsCombo_, &QComboBox::currentTextChanged, this, &PresetEditorDialog::updateFilenamePreview);
	connect(codecCombo_, &QComboBox::currentIndexChanged, this, &PresetEditorDialog::updateFilenamePreview);
	connect(formatCombo_, &QComboBox::currentIndexChanged, this, &PresetEditorDialog::updateFilenamePreview);
	connect(folderEdit_, &QLineEdit::textChanged, this, &PresetEditorDialog::updateFilenamePreview);

	v->addStretch(1);
	addPage(QStringLiteral("Output"), outputPage);

	// ===== Mouse =====
	QWidget *mousePage = makePage(v);
	mouseCursorCheck_ = new QCheckBox(QStringLiteral("Show mouse cursor"), this);
	mouseCursorCheck_->setChecked(preset.showMouseCursor);
	addCheck(v, mouseCursorCheck_,
		 QStringLiteral("Includes the cursor in the recording."));

	mouseAreaCheck_ = new QCheckBox(QStringLiteral("Highlight around cursor"), this);
	mouseAreaCheck_->setChecked(preset.showMouseArea);
	addCheck(v, mouseAreaCheck_,
		 QStringLiteral("A soft coloured ring follows the cursor."));

	highlightColor_ = QColor(QString::fromStdString(preset.mouseHighlightColor));
	if (!highlightColor_.isValid())
		highlightColor_ = QColor(0xff, 0xd5, 0x4a);
	highlightColorBtn_ = new QPushButton(this);
	setButtonColor(highlightColorBtn_, highlightColor_);
	connect(highlightColorBtn_, &QPushButton::clicked, this,
		[this]() { pickColor(highlightColor_, highlightColorBtn_); });
	QWidget *highlightColorRow = addColorField(v, QStringLiteral("Highlight color"), highlightColorBtn_);

	highlightSizeSlider_ = new QSlider(Qt::Horizontal, this);
	highlightSizeSlider_->setRange(10, 200);
	highlightSizeSlider_->setValue(preset.mouseHighlightSize > 0 ? preset.mouseHighlightSize : 60);
	// Show the exact pixel value beside the slider.
	auto *sizeRow = new QWidget(this);
	auto *sizeLayout = new QHBoxLayout(sizeRow);
	sizeLayout->setContentsMargins(0, 0, 0, 0);
	sizeLayout->setSpacing(8);
	auto *sizeValue = new QLabel(QStringLiteral("%1 px").arg(highlightSizeSlider_->value()), this);
	sizeValue->setMinimumWidth(48);
	connect(highlightSizeSlider_, &QSlider::valueChanged, sizeValue,
		[sizeValue](int px) { sizeValue->setText(QStringLiteral("%1 px").arg(px)); });
	sizeLayout->addWidget(highlightSizeSlider_, 1);
	sizeLayout->addWidget(sizeValue);
	QWidget *highlightSizeRow = addField(v, QStringLiteral("Highlight size"),
					     QStringLiteral("Diameter of the ring, in pixels."), sizeRow);
	dependsOn(mouseAreaCheck_, {highlightColorRow, highlightSizeRow});

	mouseClicksCheck_ = new QCheckBox(QStringLiteral("Show click animations"), this);
	mouseClicksCheck_->setChecked(preset.recordMouseClicks);
	addCheck(v, mouseClicksCheck_,
		 QStringLiteral("Ripples where you click, in the colours below."));

	leftColor_ = QColor(QString::fromStdString(preset.leftClickColor));
	if (!leftColor_.isValid())
		leftColor_ = QColor(0x4a, 0x90, 0xe2);
	leftColorBtn_ = new QPushButton(this);
	setButtonColor(leftColorBtn_, leftColor_);
	connect(leftColorBtn_, &QPushButton::clicked, this, [this]() { pickColor(leftColor_, leftColorBtn_); });
	QWidget *leftColorRow = addColorField(v, QStringLiteral("Left click color"), leftColorBtn_);

	rightColor_ = QColor(QString::fromStdString(preset.rightClickColor));
	if (!rightColor_.isValid())
		rightColor_ = QColor(0xe2, 0x53, 0x4a);
	rightColorBtn_ = new QPushButton(this);
	setButtonColor(rightColorBtn_, rightColor_);
	connect(rightColorBtn_, &QPushButton::clicked, this, [this]() { pickColor(rightColor_, rightColorBtn_); });
	QWidget *rightColorRow = addColorField(v, QStringLiteral("Right click color"), rightColorBtn_);
	dependsOn(mouseClicksCheck_, {leftColorRow, rightColorRow});

	mousePreview_ = new MousePreview(this);
	addField(v, QStringLiteral("Preview"), QString(), mousePreview_);
	connect(mouseAreaCheck_, &QCheckBox::toggled, this, &PresetEditorDialog::updateMousePreview);
	connect(mouseClicksCheck_, &QCheckBox::toggled, this, &PresetEditorDialog::updateMousePreview);
	connect(highlightSizeSlider_, &QSlider::valueChanged, this, &PresetEditorDialog::updateMousePreview);
	v->addStretch(1);
	addPage(QStringLiteral("Mouse"), mousePage);

	// ===== Recording areas =====
	// Area switching belongs with capture setup, rather than being buried
	// among cursor effects on the Mouse page.
	QWidget *recordingAreasPage = makePage(v);
	auto *areasHint = new QLabel(
		QStringLiteral("To record multiple areas, choose Multiple areas below and save. "
			       "Then right-click the recording frame → Multiple areas → Arrange areas…"), this);
	areasHint->setWordWrap(true);
	v->addWidget(areasHint);
	v->addSpacing(12);

	// ---- Region movement: stays put / Follow Mouse / Multiple areas ----
	// One dropdown, not two checkboxes: the two ways of moving the region are
	// exclusive, and a pair of checkboxes that untick each other reads as a
	// bug. The checkboxes still exist -- hidden -- as the state the dropdown
	// sets, which is what dependsOn() and the save path read.
	followCheck_ = new QCheckBox(this);
	followCheck_->setChecked(preset.followMouse);
	followCheck_->hide();
	multiAreaCheck_ = new QCheckBox(this);
	multiAreaCheck_->setChecked(preset.multiArea && !preset.followMouse);
	multiAreaCheck_->hide();
	regionMoveCombo_ = new QComboBox(this);
	regionMoveCombo_->setObjectName(QStringLiteral("regionMovement"));
	regionMoveCombo_->addItem(QStringLiteral("Stays put"));      // 0
	regionMoveCombo_->addItem(QStringLiteral("Follow Mouse"));   // 1
	regionMoveCombo_->addItem(QStringLiteral("Multiple areas")); // 2
	QWidget *regionMoveRow = addField(
		v, QStringLiteral("Region movement"),
		QStringLiteral("Stays put: the region records where you framed it. Follow Mouse: it pans "
			       "to keep the cursor framed. Multiple areas: it switches between same-size "
			       "areas you lay out, whichever the mouse is in. The size never changes."),
		regionMoveCombo_);
	syncRegionMoveCombo();
	connect(regionMoveCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int i) {
		// Off before on, so the two are never both ticked for a moment.
		if (i != 1)
			followCheck_->setChecked(false);
		if (i != 2)
			multiAreaCheck_->setChecked(false);
		if (i == 1)
			followCheck_->setChecked(true);
		if (i == 2)
			multiAreaCheck_->setChecked(true);
	});

	followProfileCombo_ = new QComboBox(this);
	followProfileCombo_->addItem(QStringLiteral("Instant"));        // 0
	followProfileCombo_->addItem(QStringLiteral("Smooth"));         // 1
	followProfileCombo_->addItem(QStringLiteral("Cinematic"));      // 2
	followProfileCombo_->addItem(QStringLiteral("Mobile Tutorial")); // 3
	followProfileCombo_->addItem(QStringLiteral("Custom"));         // 4
	followProfileCombo_->setCurrentIndex(std::clamp(preset.followProfile, 0, 4));
	QWidget *followProfileRow = addField(v, QStringLiteral("Follow profile"),
					     QStringLiteral("Sets both sliders below. Move one and this becomes Custom."),
					     followProfileCombo_);

	// The two sliders, each with the live value label beside it.
	const auto sliderRow = [this](QSlider *&slider, int min, int max, int value, const QString &suffix) {
		return makeSliderRow(this, slider, min, max, value, suffix);
	};

	QWidget *padRow = sliderRow(followPaddingSlider_, 0, 45, preset.followPaddingPct, QStringLiteral("%"));
	QWidget *followPadRow = addField(
		v, QStringLiteral("Mouse padding"),
		QStringLiteral("How far the cursor wanders before the region starts following."), padRow);

	QWidget *smoothRow = sliderRow(followSmoothSlider_, 0, 100, preset.followSmoothness, QString());
	QWidget *followSmoothRow =
		addField(v, QStringLiteral("Smoothness"),
			 QStringLiteral("0 reacts instantly. Higher glides — slower and steadier."),
			 smoothRow);

	followAxisCombo_ = new QComboBox(this);
	followAxisCombo_->addItem(QStringLiteral("Both directions"));  // 0
	followAxisCombo_->addItem(QStringLiteral("Horizontal only")); // 1
	followAxisCombo_->addItem(QStringLiteral("Vertical only"));   // 2
	followAxisCombo_->setCurrentIndex(std::clamp(preset.followAxis, 0, 2));
	QWidget *followAxisRow = addField(v, QStringLiteral("Follow direction"),
					  QStringLiteral("Lock an axis so it only slides one way."),
					  followAxisCombo_);

	followShortcutEdit_ = new QKeySequenceEdit(
		QKeySequence(QString::fromStdString(preset.followShortcut)), this);
#if QT_VERSION >= QT_VERSION_CHECK(6, 5, 0)
	followShortcutEdit_->setMaximumSequenceLength(1);
#endif
	QWidget *followShortcutRow =
		addField(v, QStringLiteral("Follow shortcut"),
			 QStringLiteral("Parks the camera mid-recording. Switching off glides back."),
			 followShortcutEdit_);
	dependsOn(followCheck_, {followProfileRow, followPadRow, followSmoothRow, followAxisRow,
				 followShortcutRow});
	// Only a region has anywhere to pan to. Previously this was a greyed
	// checkbox with the reason on a tooltip -- which is a tooltip nobody hovers.
	if (!modeSupportsFollowMouse(mode_)) {
		regionMoveRow->hide();
		followProfileRow->hide();
		followPadRow->hide();
		followSmoothRow->hide();
		followAxisRow->hide();
		followShortcutRow->hide();
	}

	// Profile -> sliders. Values chosen so the names mean what they say:
	// Instant snaps, Cinematic trails on a long leash, Mobile Tutorial keeps a
	// tall strip steady with a generous safe zone.
	connect(followProfileCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
		[this](int idx) {
			struct P {
				int pad, smooth;
			};
			static constexpr P kProfiles[] = {{10, 0}, {20, 50}, {30, 85}, {25, 65}};
			if (idx < 0 || idx > 3)
				return; // Custom: leave the sliders as the user set them
			followProfileApplying_ = true;
			followPaddingSlider_->setValue(kProfiles[idx].pad);
			followSmoothSlider_->setValue(kProfiles[idx].smooth);
			followProfileApplying_ = false;
		});
	// Sliders -> Custom, but only when the USER drags them -- the combo writing
	// its own profile values must not immediately un-select itself.
	const auto toCustom = [this]() {
		if (!followProfileApplying_)
			followProfileCombo_->setCurrentIndex(4);
	};
	connect(followPaddingSlider_, &QSlider::valueChanged, this, toCustom);
	connect(followSmoothSlider_, &QSlider::valueChanged, this, toCustom);

	// ---- Multi-Area ----
	multiAreaSpots_ = preset.multiAreaSpots;

	multiAreaTransitionCombo_ = new QComboBox(this);
	multiAreaTransitionCombo_->addItem(QStringLiteral("Cut"));        // 0
	multiAreaTransitionCombo_->addItem(QStringLiteral("Smooth pan")); // 1
	multiAreaTransitionCombo_->setCurrentIndex(std::clamp(preset.multiAreaTransition, 0, 1));
	QWidget *multiAreaTransitionRow = addField(
		v, QStringLiteral("Switch"),
		QStringLiteral("Cut jumps straight to the new area. Smooth pan slides there."),
		multiAreaTransitionCombo_);

	QWidget *panRow = sliderRow(multiAreaPanSlider_, 50, 3000,
				    std::clamp(preset.multiAreaPanMs, 50, 3000), QStringLiteral(" ms"));
	multiAreaPanRow_ = addField(v, QStringLiteral("Pan time"),
				    QStringLiteral("How long the slide to the new area takes."), panRow);

	QWidget *hoverRow = sliderRow(multiAreaHoverSlider_, 0, 2000,
				      std::clamp(preset.multiAreaHoverMs, 0, 2000), QStringLiteral(" ms"));
	QWidget *multiAreaHoverRow = addField(
		v, QStringLiteral("Switch delay"),
		QStringLiteral("The mouse must stay in a new area this long before the recording switches "
			       "— passing through one on the way somewhere else does not flash it."),
		hoverRow);

	auto *countBox = new QWidget(this);
	auto *countLay = new QHBoxLayout(countBox);
	countLay->setContentsMargins(0, 0, 0, 0);
	multiAreaCountLabel_ = new QLabel(countBox);
	multiAreaClearBtn_ = new QPushButton(QStringLiteral("Remove extra areas"), countBox);
	countLay->addWidget(multiAreaCountLabel_, 1);
	countLay->addWidget(multiAreaClearBtn_);
	QWidget *multiAreaCountRow = addField(
		v, QStringLiteral("Areas"),
		QStringLiteral("Lay them out on the desktop: right-click the recording frame → Multiple areas → Arrange areas…"),
		countBox);
	connect(multiAreaClearBtn_, &QPushButton::clicked, this, [this]() {
		multiAreaSpots_.clear();
		updateMultiAreaCount();
	});
	updateMultiAreaCount();

	dependsOn(multiAreaCheck_, {multiAreaTransitionRow, multiAreaHoverRow, multiAreaCountRow});
	// Pan time only means something for a pan: hidden for a cut, like every
	// other setting that does nothing in the current choice.
	const auto syncPanRow = [this]() {
		multiAreaPanRow_->setVisible(modeSupportsFollowMouse(mode_) && multiAreaCheck_->isChecked() &&
					     multiAreaTransitionCombo_->currentIndex() == 1);
	};
	connect(multiAreaTransitionCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
		syncPanRow);
	connect(multiAreaCheck_, &QCheckBox::toggled, this, syncPanRow);
	syncPanRow();
	// A page reset or a loaded preset sets the checks; the dropdown follows.
	connect(followCheck_, &QCheckBox::toggled, this, &PresetEditorDialog::syncRegionMoveCombo);
	connect(multiAreaCheck_, &QCheckBox::toggled, this, &PresetEditorDialog::syncRegionMoveCombo);
	if (!modeSupportsFollowMouse(mode_)) {
		multiAreaTransitionRow->hide();
		multiAreaPanRow_->hide();
		multiAreaHoverRow->hide();
		multiAreaCountRow->hide();
	}

	v->addStretch(1);
	pages.insert(1, {QStringLiteral("Recording areas"), recordingAreasPage});

	// ===== Spotlight =====
	// The recorded display's width, for the preview's scaling. Resolved here
	// rather than in the preview so the maths lives with the preset that knows
	// which monitor it records.
	{
		const QList<QScreen *> screens = QGuiApplication::screens();
		if (!screens.isEmpty()) {
			const int idx = std::clamp(preset.monitorIndex, 0, int(screens.size()) - 1);
			const QScreen *sc = screens.at(idx);
			spotScreenW_ = std::max(320, int(sc->geometry().width() * sc->devicePixelRatio()));
		}
	}
	// Everything but a patch around the cursor goes dark. Drawn by the same
	// desktop overlay as the cursor highlight, which is what puts it in the
	// recording -- and also means your own screen really does go dark while it
	// is lit. That is a feature: you see what the viewer sees.
	QWidget *spotPage = makePage(v);
	spotCheck_ = new QCheckBox(QStringLiteral("Spotlight"), this);
	spotCheck_->setChecked(preset.spotlightEnabled);
	addCheck(v, spotCheck_,
		 QStringLiteral("Darkens everything but an area around the mouse. Your screen too."));

	spotShortcutEdit_ = new QKeySequenceEdit(
		QKeySequence(QString::fromStdString(preset.spotlightShortcut)), this);
#if QT_VERSION >= QT_VERSION_CHECK(6, 5, 0)
	spotShortcutEdit_->setMaximumSequenceLength(1);
#endif
	QWidget *spotShortcutRow =
		addField(v, QStringLiteral("Spotlight shortcut"),
			 QStringLiteral("Press to turn on, again to turn off. Works system-wide."),
			 spotShortcutEdit_);

	QSlider *spotSize = nullptr;
	QWidget *spotSizeRow = makeSliderRow(this, spotSize, SpotlightParams::kMinSize,
					     SpotlightParams::kMaxSize, preset.spotlightSize,
					     QStringLiteral(" px"), 20);
	spotSizeSlider_ = spotSize;
	QWidget *spotSizeField = addField(v, QStringLiteral("Area size"),
					  QStringLiteral("Width of the lit area, in screen pixels."),
					  spotSizeRow);

	QSlider *spotDark = nullptr;
	QWidget *spotDarkRow = makeSliderRow(this, spotDark, 0, SpotlightParams::kMaxDark,
					     preset.spotlightDarkPct, QStringLiteral("%"), 5);
	spotDarkSlider_ = spotDark;
	QWidget *spotDarkField = addField(v, QStringLiteral("Dark area opacity"),
					  QStringLiteral("How dark the rest goes. Never fully black, deliberately."),
					  spotDarkRow);

	QSlider *spotRound = nullptr;
	QWidget *spotRoundRow = makeSliderRow(this, spotRound, 0, 100, preset.spotlightRoundness,
					      QStringLiteral("%"), 5);
	spotRoundSlider_ = spotRound;
	QWidget *spotRoundField = addField(v, QStringLiteral("Area roundness"),
					   QStringLiteral("0% is a rectangle, 100% a circle."),
					   spotRoundRow);

	spotStartOnCheck_ = new QCheckBox(QStringLiteral("Start recordings with the spotlight on"), this);
	spotStartOnCheck_->setChecked(preset.spotlightStartOn);
	QWidget *spotStartRow =
		addCheck(v, spotStartOnCheck_,
			 QStringLiteral("Otherwise recordings start normal and wait for the shortcut."));

	spotPreview_ = new SpotlightPreview(this);
	QWidget *spotPreviewRow = addField(v, QStringLiteral("Preview"),
					   QStringLiteral("Move the mouse here to see it follow."),
					   spotPreview_);
	// The preview goes with the rest: with the feature off there is nothing to
	// preview, and a live spotlight demo under an unticked box invites the
	// question of whether it is on.
	dependsOn(spotCheck_, {spotShortcutRow, spotSizeField, spotDarkField, spotRoundField,
			       spotStartRow, spotPreviewRow});

	// Every setting on this page feeds the preview, and the preview is the
	// reason the page is usable at all — the numbers alone say very little
	// about what 70% dark or 40% round looks like.
	const auto spotChanged = [this]() { syncSpotlightPreview(); };
	connect(spotCheck_, &QCheckBox::toggled, this, spotChanged);
	connect(spotSizeSlider_, &QSlider::valueChanged, this, spotChanged);
	connect(spotDarkSlider_, &QSlider::valueChanged, this, spotChanged);
	connect(spotRoundSlider_, &QSlider::valueChanged, this, spotChanged);
	syncSpotlightPreview();

	v->addStretch(1);
	addPage(QStringLiteral("Spotlight"), spotPage);

	// ===== Zoom =====
	// Press a key mid-recording and the picture pushes in on the cursor; press
	// it again and it pulls back out. Works in every capture mode: it scales
	// the captured picture inside whatever canvas the recording has, so it does
	// not care whether that canvas is a display or a region.
	QWidget *zoomPage = makePage(v);
	zoomCheck_ = new QCheckBox(QStringLiteral("Automatic Zoom"), this);
	zoomCheck_->setChecked(preset.zoomEnabled);
	addCheck(v, zoomCheck_,
		 QStringLiteral("A shortcut zooms in on the mouse, and back out again."));

	zoomShortcutEdit_ = new QKeySequenceEdit(
		QKeySequence(QString::fromStdString(preset.zoomShortcut)), this);
#if QT_VERSION >= QT_VERSION_CHECK(6, 5, 0)
	// One chord: RegisterHotKey knows nothing about sequences.
	zoomShortcutEdit_->setMaximumSequenceLength(1);
#endif
	QWidget *zoomShortcutRow =
		addField(v, QStringLiteral("Zoom shortcut"),
			 QStringLiteral("Press to zoom in, again to zoom out. Works system-wide."),
			 zoomShortcutEdit_);

	QSlider *zoomPercentSlider = nullptr;
	QWidget *zoomPctRow = makeSliderRow(this, zoomPercentSlider, ZoomParams::kMinPercent,
					    ZoomParams::kMaxPercent, preset.zoomPercent,
					    QStringLiteral("%"), 5);
	zoomPercentSlider_ = zoomPercentSlider;
	QWidget *zoomPctField =
		addField(v, QStringLiteral("Zoom percentage"),
			 QStringLiteral("200% shows half the screen, twice the size. Past 300% softens."),
			 zoomPctRow);

	QSlider *zoomAnimSlider = nullptr;
	QWidget *zoomAnimRow = makeSliderRow(this, zoomAnimSlider, 0, 1500, preset.zoomAnimMs,
					     QStringLiteral(" ms"), 50);
	zoomAnimSlider_ = zoomAnimSlider;
	QWidget *zoomAnimField = addField(v, QStringLiteral("Zoom animation speed"),
					  QStringLiteral("How long the push-in takes. 0 cuts straight there."),
					  zoomAnimRow);

	QSlider *zoomSmoothSlider = nullptr;
	QWidget *zoomSmoothRow = makeSliderRow(this, zoomSmoothSlider, 0, 100,
					       preset.zoomFollowSmoothness, QString());
	zoomFollowSmoothSlider_ = zoomSmoothSlider;
	QWidget *zoomSmoothField = addField(v, QStringLiteral("Mouse follow speed"),
					    QStringLiteral("How the zoomed frame chases the cursor. 0 is glued."),
					    zoomSmoothRow);

	QSlider *zoomPadSlider = nullptr;
	QWidget *zoomPadRow = makeSliderRow(this, zoomPadSlider, 0, 45, preset.zoomFollowPaddingPct,
					    QStringLiteral("%"), 5);
	zoomFollowPadSlider_ = zoomPadSlider;
	QWidget *zoomPadField = addField(v, QStringLiteral("Mouse padding"),
					 QStringLiteral("How far the cursor wanders before the frame follows."),
					 zoomPadRow);

	zoomFollowAxisCombo_ = new QComboBox(this);
	zoomFollowAxisCombo_->addItem(QStringLiteral("Both directions")); // 0
	zoomFollowAxisCombo_->addItem(QStringLiteral("Horizontal only")); // 1
	zoomFollowAxisCombo_->addItem(QStringLiteral("Vertical only"));   // 2
	zoomFollowAxisCombo_->setCurrentIndex(std::clamp(preset.zoomFollowAxis, 0, 2));
	QWidget *zoomAxisField = addField(v, QStringLiteral("Mouse follow mode"),
					  QStringLiteral("Lock an axis so the zoom only slides one way."),
					  zoomFollowAxisCombo_);

	zoomPreview_ = new ZoomPreview(this);
	QWidget *zoomPreviewRow =
		addField(v, QStringLiteral("Preview"),
			 QStringLiteral("Zooms in and out on its own. Move the mouse over it."),
			 zoomPreview_);

	// Every slider on this page describes behaviour over time -- how long the
	// push-in takes, how tightly the frame chases, how far the cursor may roam
	// first -- and a number says none of that. The preview runs the recorder's
	// own ZoomMode with these exact values.
	const auto zoomChanged = [this]() { syncZoomPreview(); };
	connect(zoomCheck_, &QCheckBox::toggled, this, zoomChanged);
	connect(zoomPercentSlider_, &QSlider::valueChanged, this, zoomChanged);
	connect(zoomAnimSlider_, &QSlider::valueChanged, this, zoomChanged);
	connect(zoomFollowSmoothSlider_, &QSlider::valueChanged, this, zoomChanged);
	connect(zoomFollowPadSlider_, &QSlider::valueChanged, this, zoomChanged);
	connect(zoomFollowAxisCombo_, &QComboBox::currentIndexChanged, this, zoomChanged);
	syncZoomPreview();

	dependsOn(zoomCheck_, {zoomShortcutRow, zoomPctField, zoomAnimField, zoomSmoothField,
			       zoomPadField, zoomAxisField, zoomPreviewRow});

	v->addStretch(1);
	addPage(QStringLiteral("Zoom"), zoomPage);

	// ===== Webcam (recorded as a separate synchronized file) =====
	QWidget *webcamPage = makePage(v);
	webcamCheck_ = new QCheckBox(QStringLiteral("Record webcam as a separate video file"), this);
	webcamCheck_->setChecked(preset.webcamEnabled);
	addCheck(v, webcamCheck_,
		 QStringLiteral("Saves the camera to its own file, kept in sync."));

	const std::vector<AudioDevice> cams = WebcamRecorder::cameras();
	webcamDeviceCombo_ = new QComboBox(this);
	for (const AudioDevice &cam : cams)
		webcamDeviceCombo_->addItem(QString::fromStdString(cam.name), QString::fromStdString(cam.id));
	if (webcamDeviceCombo_->count() == 0)
		webcamDeviceCombo_->addItem(QStringLiteral("(no camera detected)"), QString());
	{
		// Keep a saved camera that isn't connected right now selected instead
		// of silently switching (and re-saving) the first list entry.
		const QString savedId = QString::fromStdString(preset.webcamDeviceId);
		int di = webcamDeviceCombo_->findData(savedId);
		if (di < 0 && !savedId.isEmpty()) {
			webcamDeviceCombo_->addItem(QStringLiteral("(saved camera — not connected)"), savedId);
			di = webcamDeviceCombo_->count() - 1;
		}
		if (di >= 0)
			webcamDeviceCombo_->setCurrentIndex(di);
	}
	QWidget *webcamDeviceRow = addField(v, QStringLiteral("Camera"),
					    QStringLiteral("Which webcam to record."), webcamDeviceCombo_);

	// Diagnostic status line: explain an empty list (plugin missing / privacy /
	// not connected) or confirm success.
	auto *camStatus = new QLabel(this);
	camStatus->setWordWrap(true);
	QString statusText;
	QString statusColor;
#if defined(__APPLE__)
	if (!WebcamRecorder::supported()) {
		statusText = QStringLiteral("The camera plugin could not load. Launch Harpia from Harpia.app.");
		statusColor = QStringLiteral("#e5484d");
	} else if (cameraAccessStatus() != CameraAccess::Allowed) {
		statusText = QStringLiteral("Press Record with the webcam enabled to request camera access. "
					    "You can also allow Harpia in System Settings › Privacy & Security › Camera.");
		statusColor = QStringLiteral("#d29922");
	} else if (cams.empty()) {
		statusText = QStringLiteral("No cameras detected. Connect a webcam or close apps that may be using it.");
		statusColor = QStringLiteral("#d29922");
	} else {
		statusText = QStringLiteral("%1 camera(s) detected.").arg(cams.size());
		statusColor = QStringLiteral("#3fb950");
	}
#else
	if (!WebcamRecorder::supported()) {
		statusText = QStringLiteral(
			"Webcam capture is not available in this build. Install the Visual Studio "
			"<a style=\"color:#f0a0a3;\" "
			"href=\"https://learn.microsoft.com/cpp/build/vscpp-step-0-installation\">"
			"\"C++ ATL for latest v143 build tools\"</a> component and rebuild to enable it.");
		statusColor = QStringLiteral("#e5484d");
	} else if (!cams.empty()) {
		statusText = cams.size() == 1
				     ? QStringLiteral("Camera detected: %1")
					       .arg(QString::fromStdString(cams.front().name))
				     : QStringLiteral("%1 cameras detected.").arg(cams.size());
		statusColor = QStringLiteral("#3fb950");
	} else if (cameraAccessStatus() == CameraAccess::DeniedByPrivacy) {
		statusText = QStringLiteral(
			"No cameras detected. This may be because camera access is disabled for desktop "
			"applications. Check your Windows Privacy & Security > Camera settings and ensure "
			"\"Let desktop apps access your camera\" is enabled.");
		statusColor = QStringLiteral("#e5484d");
	} else {
		statusText = QStringLiteral(
			"No cameras detected. Make sure a camera is connected and not already in use by "
			"another application. If it still doesn't appear, check Windows Privacy & Security "
			"> Camera settings and ensure desktop apps are allowed to access the camera.");
		statusColor = QStringLiteral("#d29922");
	}
#endif
	camStatus->setText(statusText);
	camStatus->setStyleSheet(QStringLiteral("color:%1;").arg(statusColor));
	camStatus->setOpenExternalLinks(true); // the ATL install link opens in the browser
	camStatus->setTextInteractionFlags(Qt::TextBrowserInteraction);
	v->addWidget(camStatus);
	v->addSpacing(8);

	webcamResCombo_ = new QComboBox(this);
	for (const char *r : {"1920x1080", "1280x720", "640x480"})
		webcamResCombo_->addItem(QString::fromUtf8(r), QString::fromUtf8(r));
	{
		const QString wres = QStringLiteral("%1x%2").arg(preset.webcamWidth).arg(preset.webcamHeight);
		int ri = webcamResCombo_->findData(wres);
		if (ri < 0) {
			webcamResCombo_->addItem(wres, wres);
			ri = webcamResCombo_->count() - 1;
		}
		webcamResCombo_->setCurrentIndex(ri);
	}
	QWidget *webcamResRow =
		addField(v, QStringLiteral("Webcam resolution"),
			 QStringLiteral("Capture size of the camera file. Independent of the screen."),
			 webcamResCombo_);

	webcamFpsCombo_ = new QComboBox(this);
	webcamFpsCombo_->setEditable(true);
	webcamFpsCombo_->setValidator(new QIntValidator(1, 240, webcamFpsCombo_));
	for (int val : {24, 30, 60})
		webcamFpsCombo_->addItem(QString::number(val));
	webcamFpsCombo_->setCurrentText(QString::number(preset.webcamFps > 0 ? preset.webcamFps : 30));
	QWidget *webcamFpsRow = addField(v, QStringLiteral("Webcam frame rate"),
					 QStringLiteral("Frames per second for the camera file."),
					 webcamFpsCombo_);

	webcamCustomFolderCheck_ = new QCheckBox(QStringLiteral("Use a custom folder for the webcam file"), this);
	webcamCustomFolderCheck_->setChecked(preset.webcamUseCustomFolder);
	QWidget *webcamFolderCheckRow =
		addCheck(v, webcamCustomFolderCheck_,
			 QStringLiteral("Send the camera file somewhere other than beside the recording."));

	webcamFolderEdit_ = new QLineEdit(QString::fromStdString(preset.webcamFolder), this);
	webcamFolderEdit_->setPlaceholderText(QStringLiteral("Same folder as the screen recording"));
	auto *wcBrowse = new QPushButton(QStringLiteral("Browse…"), this);
	connect(wcBrowse, &QPushButton::clicked, this, [this]() {
		const QString dir =
			QFileDialog::getExistingDirectory(this, QStringLiteral("Webcam output folder"),
							  webcamFolderEdit_->text());
		if (!dir.isEmpty())
			webcamFolderEdit_->setText(dir);
	});
	QWidget *webcamFolderRow = addField(v, QStringLiteral("Webcam folder"), QString(),
					    folderRowWidget(webcamFolderEdit_, wcBrowse));

	// Two levels deep: the folder picker needs the webcam on AND a custom
	// folder asked for, so it cannot go through dependsOn() alone -- that
	// watches one box, and the outer one would show the picker again the
	// moment the webcam was switched back on.
	const auto syncWebcamRows = [this, webcamDeviceRow, webcamResRow, webcamFpsRow,
				     webcamFolderCheckRow, webcamFolderRow]() {
		const bool on = webcamCheck_->isChecked();
		webcamDeviceRow->setVisible(on);
		webcamResRow->setVisible(on);
		webcamFpsRow->setVisible(on);
		webcamFolderCheckRow->setVisible(on);
		webcamFolderRow->setVisible(on && webcamCustomFolderCheck_->isChecked());
	};
	connect(webcamCheck_, &QCheckBox::toggled, this, syncWebcamRows);
	connect(webcamCustomFolderCheck_, &QCheckBox::toggled, this, syncWebcamRows);
	syncWebcamRows();
	v->addStretch(1);
	addPage(QStringLiteral("Webcam"), webcamPage);

	// ===== Hotkeys =====
	// App-wide, not per preset: which key starts a recording is a property of
	// the keyboard in front of the user, not of the format being recorded.
	// Stored in QSettings; the main window re-registers on save.
	QWidget *hotkeysPage = makePage(v);
	{
		// The one page in a per-preset dialog whose settings are not per
		// preset. It says so in a caption at the bottom already; the caption
		// is easy to miss when the two fields above it look exactly like the
		// forty other fields in this dialog.
		auto *banner = new QLabel(QStringLiteral("These keys belong to the app, not to this "
							 "preset — changing them changes them everywhere."),
					  this);
		banner->setWordWrap(true); // a warning about scope, not an explanation: stays visible
		banner->setStyleSheet(QStringLiteral("color:#d29922; border:1px solid #4a3f1e; "
						     "background:#2b2415; border-radius:4px; padding:6px;"));
		v->addWidget(banner);
		v->addSpacing(10);
		QSettings hk(QStringLiteral("Harpia"), QStringLiteral("Recorder"));
		recordKeyEdit_ = new QKeySequenceEdit(
			QKeySequence(hk.value(QStringLiteral("hotkeys/record"), QStringLiteral("F9"))
					     .toString()),
			this);
#if QT_VERSION >= QT_VERSION_CHECK(6, 5, 0)
		// One chord only -- RegisterHotKey knows no sequences. Older Qt lacks
		// the setter; the mapping refuses multi-chord input regardless.
		recordKeyEdit_->setMaximumSequenceLength(1);
#endif
		addField(v, QStringLiteral("Start / stop recording"),
			 QStringLiteral("Works system-wide on Windows. Harpia does not need focus."),
			 recordKeyEdit_);
		pauseKeyEdit_ = new QKeySequenceEdit(
			QKeySequence(hk.value(QStringLiteral("hotkeys/pause"), QStringLiteral("F10"))
					     .toString()),
			this);
#if QT_VERSION >= QT_VERSION_CHECK(6, 5, 0)
		pauseKeyEdit_->setMaximumSequenceLength(1);
#endif
		addField(v, QStringLiteral("Pause / resume"),
			 QStringLiteral("Same rules. GIF recordings cannot pause at all."),
			 pauseKeyEdit_);
	}
	v->addStretch(1);
	addPage(QStringLiteral("Hotkeys"), hotkeysPage);

	// ===== Advanced =====
	QWidget *advancedPage = makePage(v);
	gpuCheck_ = new QCheckBox(QStringLiteral("Use GPU compression while recording"), this);
	gpuCheck_->setObjectName(QStringLiteral("recordingGpuCompression"));
	gpuCheck_->setChecked(preset.gpuCompression);
	gpuCompressionRow_ = addCheck(v, gpuCheck_,
		QStringLiteral("Encodes on the graphics card. Much lighter on the system."));
	frameRateModeCombo_ = new QComboBox(this);
	frameRateModeCombo_->addItem(QStringLiteral("Constant (CFR)"), int(FrameRateMode::CFR));
	frameRateModeCombo_->addItem(QStringLiteral("Variable (VFR)"), int(FrameRateMode::VFR));
	frameRateModeCombo_->setCurrentIndex(frameRateModeCombo_->findData(int(preset.frameRateMode)));
	frameRateModeRow_ = addField(
		v, QStringLiteral("Frame rate mode"),
		QStringLiteral("CFR is safest for editing. VFR adapts frame timing, but some editors struggle with it."),
		frameRateModeCombo_);

	auto *bitrateControl = new QWidget(this);
	auto *bitrateControls = new QGridLayout(bitrateControl);
	bitrateControls->setContentsMargins(0, 0, 0, 0);
	bitrateControls->setHorizontalSpacing(8);
	bitrateControls->setVerticalSpacing(2);
	bitrateSlider_ = new QSlider(Qt::Horizontal, this);
	bitrateSlider_->setObjectName(QStringLiteral("recordingBitrate"));
	bitrateSlider_->setAccessibleName(QStringLiteral("Video bitrate"));
	bitrateSlider_->setRange(0, kBitrateSliderSteps);
	bitrateSlider_->setPageStep(50);
	bitrateSlider_->setTracking(true);
	bitrateSlider_->setToolTip(QStringLiteral(
		"Drag to change bitrate and see the size estimate below. Far left selects Auto. Use the number box for an exact value."));
	bitrateSpin_ = new QSpinBox(this);
	bitrateSpin_->setObjectName(QStringLiteral("customRecordingBitrate"));
	bitrateSpin_->setAccessibleName(QStringLiteral("Video bitrate in kilobits per second"));
	bitrateSpin_->setRange(0, 500000);
	bitrateSpin_->setSpecialValueText(QStringLiteral("Auto"));
	bitrateSpin_->setSingleStep(500);
	bitrateSpin_->setGroupSeparatorShown(true);
	bitrateSpin_->setSuffix(QStringLiteral(" kbps"));
	bitrateSpin_->setKeyboardTracking(false);
	bitrateSpin_->setToolTip(QStringLiteral("Enter an exact bitrate from 500 to 500,000 kbps, or 0 for Auto."));
	bitrateSpin_->setValue(preset.videoBitrateKbps > 0 ? std::max(500, preset.videoBitrateKbps) : 0);
	bitrateSlider_->setValue(sliderPositionForBitrate(bitrateSpin_->value()));
	bitrateControls->addWidget(bitrateSlider_, 0, 0);
	bitrateControls->addWidget(bitrateSpin_, 0, 1);
	bitrateControls->setColumnStretch(0, 1);
	auto *bitrateEnds = new QWidget(this);
	auto *bitrateEndsLayout = new QHBoxLayout(bitrateEnds);
	bitrateEndsLayout->setContentsMargins(0, 0, 0, 0);
	bitrateEndsLayout->addWidget(new QLabel(QStringLiteral("Auto"), this));
	bitrateEndsLayout->addStretch();
	bitrateEndsLayout->addWidget(new QLabel(QStringLiteral("500 Mbps"), this));
	bitrateControls->addWidget(bitrateEnds, 1, 0);
	connect(bitrateSlider_, &QSlider::valueChanged, this, [this](int position) {
		// Do not map the rounded value back onto the handle mid-drag.
		const QSignalBlocker block(bitrateSpin_);
		bitrateSpin_->setValue(bitrateAtSliderPosition(position));
		updateValidation();
	});
	connect(bitrateSpin_, &QSpinBox::valueChanged, this, [this](int kbps) {
		if (kbps > 0 && kbps < 500) {
			const QSignalBlocker block(bitrateSpin_);
			bitrateSpin_->setValue(500);
			kbps = 500;
		}
		const QSignalBlocker block(bitrateSlider_);
		bitrateSlider_->setValue(sliderPositionForBitrate(kbps));
		updateValidation();
	});

	bitrateRow_ = addField(v, QStringLiteral("Bitrate"),
			       QStringLiteral("A numeric bitrate controls video size. Higher values leave more room for detail. Auto targets quality instead."),
			       bitrateControl);
	auto *bitrateLayout = qobject_cast<QVBoxLayout *>(bitrateRow_->layout());
	bitrateGuide_ = new QLabel(this);
	bitrateGuide_->setObjectName(QStringLiteral("recordingBitrateGuide"));
	bitrateGuide_->setTextFormat(Qt::PlainText);
	bitrateGuide_->setWordWrap(true);
	bitrateGuide_->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
	bitrateGuide_->setStyleSheet(QStringLiteral(
		"QLabel{color:#c8ccd4; background:#22262d; border:1px solid #3a3f48; border-radius:6px; padding:10px;}"));
	bitrateLayout->addWidget(bitrateGuide_);
	v->addStretch(1);
	addPage(QStringLiteral("Advanced"), advancedPage);

#ifdef HARPIA_HAVE_YTDLP
	// ===== Downloads (yt-dlp) =====
	// Not a preset setting -- it is about the machine, not the recording -- but
	// this is where people look for settings, and a page that saves as you
	// type needs no OK. The widget owns the whole thing.
	{
		QWidget *dlPage = makePage(v);
		v->addWidget(new YtDlpSettingsWidget(dlPage));
		v->addStretch(1);
		addPage(QStringLiteral("Downloads"), dlPage);
	}
#endif

	// ===== System =====
	// Also about the machine: the graphics card on two-GPU laptops. Only where
	// the operating system has the choice (Windows).
	if (os_integration::gpuPreferenceSupported()) {
		QWidget *sysPage = makePage(v);
		v->addWidget(new SystemSettingsWidget(sysPage));
		v->addStretch(1);
		addPage(QStringLiteral("System"), sysPage);
	}

	// ---- Which pages this preset actually has ---------------------------
	const auto pageApplies = [this](const QString &title) {
		if (title == QStringLiteral("Video"))
			return modeHasVideo(mode_);
		if (title == QStringLiteral("Advanced"))
			return modeUsesVideoEncoder(mode_);
		if (title == QStringLiteral("Mouse"))
			return modeSupportsMouseFx(mode_);
		if (title == QStringLiteral("Recording areas"))
			return modeUsesRegion(mode_);
		if (title == QStringLiteral("Spotlight"))
			return modeSupportsSpotlight(mode_);
		if (title == QStringLiteral("Guides"))
			return modeSupportsGuides(mode_);
		if (title == QStringLiteral("Zoom"))
			return modeSupportsZoom(mode_);
		if (title == QStringLiteral("Webcam"))
			return modeSupportsWebcam(mode_);
		return true; // Recording, Audio, Output, Hotkeys apply to everything
	};

	int hidden = 0;
	for (const auto &entry : pages) {
		if (pageApplies(entry.first)) {
			// A thin unselectable gap above Hotkeys, so the app-wide page
			// reads as a different kind of thing rather than the last item
			// in a list of preset settings.
			if (entry.first == QStringLiteral("Hotkeys")) {
				auto *gap = new QListWidgetItem;
				gap->setFlags(Qt::NoItemFlags);
				gap->setSizeHint(QSize(0, 10));
				nav_->addItem(gap);
			}
			const int pageIndex = stack->addWidget(entry.second);
			auto *item = new QListWidgetItem(entry.first);
			// Which page this row shows, because the separators mean the
			// row number and the page number no longer agree.
			item->setData(Qt::UserRole, pageIndex);
			nav_->addItem(item);
		} else {
			// Still built, still parented, just not reachable: every widget
			// on it keeps the preset's stored value, and accept() writes it
			// back untouched. Switching the capture mode back brings the page
			// and its settings back exactly as they were.
			++hidden;
			entry.second->setParent(this);
			entry.second->hide();
		}
	}

	// ---- Search: every setting, by anything written on it ----------------
	// Eleven pages and forty-odd settings, and the only way to find one was to
	// remember which page it lived on. The text comes from the rows themselves
	// -- their labels, descriptions and checkbox captions -- so a setting is
	// findable by its description as well as its title, and nothing has to be
	// kept in step by hand.
	for (int i = 0; i < nav_->count(); ++i) {
		QListWidgetItem *navItem = nav_->item(i);
		if (!navItem->data(Qt::UserRole).isValid())
			continue; // a separator
		auto *page = qobject_cast<QScrollArea *>(stack->widget(navItem->data(Qt::UserRole).toInt()));
		if (!page || !page->widget())
			continue;
		for (QObject *child : page->widget()->children()) {
			auto *row = qobject_cast<QWidget *>(child);
			if (!row)
				continue;
			QString text = navItem->text();
			for (const QLabel *l : row->findChildren<QLabel *>())
				text += QLatin1Char(' ') + l->text();
			for (const QAbstractButton *b : row->findChildren<QAbstractButton *>())
				text += QLatin1Char(' ') + b->text();
			for (const QComboBox *combo : row->findChildren<QComboBox *>())
				for (int item = 0; item < combo->count(); ++item)
					text += QLatin1Char(' ') + combo->itemText(item);
			if (auto *asLabel = qobject_cast<QLabel *>(row))
				text += QLatin1Char(' ') + asLabel->text();
			searchRows_.push_back({row, i, text.toLower()});
		}
	}

	searchEdit_ = new QLineEdit(this);
	searchEdit_->setPlaceholderText(QStringLiteral("Search settings…"));
	searchEdit_->setClearButtonEnabled(true);
	searchEdit_->setFixedWidth(nav_->width());
	connect(searchEdit_, &QLineEdit::textChanged, this, &PresetEditorDialog::applySearch);

	// ---- Assemble: header on top, nav | pages, buttons at the bottom ----
	connect(nav_, &QListWidget::currentItemChanged, this,
		[stack](QListWidgetItem *cur, QListWidgetItem *) {
			if (cur && cur->data(Qt::UserRole).isValid())
				stack->setCurrentIndex(cur->data(Qt::UserRole).toInt());
		});
	nav_->setCurrentRow(0);

	auto *navColumn = new QVBoxLayout;
	navColumn->setContentsMargins(0, 0, 0, 0);
	navColumn->addWidget(searchEdit_);
	navColumn->addWidget(nav_, 1);
	if (hidden > 0) {
		// Said out loud, because a page that is simply gone reads as a bug --
		// and the setting that brings it back is on the main window, not here.
		auto *note = new QLabel(QStringLiteral("Some pages don't apply to %1.")
						.arg(recordModeLabel(mode_)),
					this);
		note->setWordWrap(true);
		note->setStyleSheet(QStringLiteral("color:#8a8f98; font-size:11px;"));
		note->setFixedWidth(nav_->width());
		navColumn->addWidget(note);
	}

	auto *body = new QHBoxLayout;
	body->addLayout(navColumn);
	body->addWidget(stack, 1);

	auto *resetBtn = new QPushButton(QStringLiteral("Reset page"), this);
	resetBtn->setToolTip(QStringLiteral("Put this page back to the default settings."));
	connect(resetBtn, &QPushButton::clicked, this, &PresetEditorDialog::resetCurrentPage);

	auto *buttons = new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Cancel, this);
	buttons->addButton(resetBtn, QDialogButtonBox::ResetRole);
	connect(buttons, &QDialogButtonBox::accepted, this, &PresetEditorDialog::accept);
	connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
	// Enter in a line edit (name, filename template, editable fps combos) must
	// not trigger Save-and-close mid-edit — no default button in this dialog.
	for (QAbstractButton *b : buttons->buttons()) {
		if (auto *pb = qobject_cast<QPushButton *>(b)) {
			pb->setAutoDefault(false);
			pb->setDefault(false);
		}
	}

	auto *layout = new QVBoxLayout(this);
	layout->addLayout(header);
	layout->addLayout(body, 1);
	layout->addWidget(buttons);

	connect(formatCombo_, &QComboBox::currentIndexChanged, this, &PresetEditorDialog::updateValidation);
	connect(codecCombo_, &QComboBox::currentIndexChanged, this, &PresetEditorDialog::updateValidation);
	connect(fpsCombo_, &QComboBox::currentTextChanged, this, &PresetEditorDialog::updateValidation);
	updateValidation();
	updateMousePreview();
	updateFilenamePreview();

	// The dots follow the widgets. Polled rather than wired to every control on
	// every page: forty-odd connections to keep in step is precisely the kind
	// of list that goes stale, and comparing two presets twice a second costs
	// nothing measurable.
	refreshChangedMarks();
	auto *markTimer = new QTimer(this);
	markTimer->setInterval(400);
	connect(markTimer, &QTimer::timeout, this, &PresetEditorDialog::refreshChangedMarks);
	markTimer->start();

	// Reopen where it was left. The size mattered more once pages started
	// hiding what does not apply: the window was sized for the fullest page
	// this dialog ever had, and most of them no longer fill it.
	{
		QSettings ui(QStringLiteral("Harpia"), QStringLiteral("Recorder"));
		const QSize saved = ui.value(QStringLiteral("presetEditor/size")).toSize();
		resize(saved.isValid() && saved.width() > 300 && saved.height() > 300 ? saved
										     : QSize(640, 580));
		const QString page = ui.value(QStringLiteral("presetEditor/page")).toString();
		if (!page.isEmpty())
			showPage(page); // no-op if that page does not apply to this preset
	}
}

namespace {

// Which preset fields each page owns, written once and used twice: to reset a
// page to defaults, and to mark a page that differs from them. A generic lambda
// means the list does not have to be repeated per type.
//
// Hotkeys is deliberately absent: those keys are app-wide, so "reset this page"
// there would reach outside the preset entirely.
//
// outputFolder is absent for the same kind of reason -- resetting the Output
// page should tidy the filename template, not throw away where recordings go.
template <class F> void forEachPageField(const QString &page, F &&f)
{
	if (page == QStringLiteral("Recording")) {
		f(&Preset::countdownSeconds);
		f(&Preset::idleTimeoutSeconds);
		f(&Preset::minRecordingSeconds);
		f(&Preset::autoSplit);
		f(&Preset::autoSplitMode);
		f(&Preset::autoSplitMinutes);
		f(&Preset::autoSplitSizeMB);
		f(&Preset::showScreenBorder);
		f(&Preset::screenBorderColor);
		f(&Preset::screenBorderThickness);
		f(&Preset::regionMoveHandle);
	} else if (page == QStringLiteral("Guides")) {
		f(&Preset::showGuides);
		f(&Preset::guideKinds);
		f(&Preset::guideColor);
		f(&Preset::guideOpacityPct);
		f(&Preset::guideThickness);
		f(&Preset::guidesShortcut);
	} else if (page == QStringLiteral("Video")) {
		f(&Preset::format);
		f(&Preset::codec);
		f(&Preset::fps);
	} else if (page == QStringLiteral("Audio")) {
		f(&Preset::recordDesktopAudio);
		f(&Preset::micDeviceIds);
		f(&Preset::desktopVolume);
		f(&Preset::micVolumes);
		f(&Preset::audioBitrateKbps);
	} else if (page == QStringLiteral("Output")) {
		f(&Preset::filenameTemplate);
		f(&Preset::googleDriveLink);
	} else if (page == QStringLiteral("Mouse")) {
		f(&Preset::showMouseCursor);
		f(&Preset::showMouseArea);
		f(&Preset::mouseHighlightColor);
		f(&Preset::mouseHighlightSize);
		f(&Preset::recordMouseClicks);
		f(&Preset::leftClickColor);
		f(&Preset::rightClickColor);
	} else if (page == QStringLiteral("Recording areas")) {
		f(&Preset::followMouse);
		f(&Preset::followPaddingPct);
		f(&Preset::followSmoothness);
		f(&Preset::followAxis);
		f(&Preset::followProfile);
		f(&Preset::followShortcut);
		// Not multiAreaSpots: resetting a page's settings should not throw
		// away a layout arranged on the desktop.
		f(&Preset::multiArea);
		f(&Preset::multiAreaTransition);
		f(&Preset::multiAreaPanMs);
		f(&Preset::multiAreaHoverMs);
	} else if (page == QStringLiteral("Spotlight")) {
		f(&Preset::spotlightEnabled);
		f(&Preset::spotlightStartOn);
		f(&Preset::spotlightSize);
		f(&Preset::spotlightDarkPct);
		f(&Preset::spotlightRoundness);
		f(&Preset::spotlightShortcut);
	} else if (page == QStringLiteral("Zoom")) {
		f(&Preset::zoomEnabled);
		f(&Preset::zoomPercent);
		f(&Preset::zoomAnimMs);
		f(&Preset::zoomFollowSmoothness);
		f(&Preset::zoomFollowPaddingPct);
		f(&Preset::zoomFollowAxis);
		f(&Preset::zoomShortcut);
	} else if (page == QStringLiteral("Webcam")) {
		f(&Preset::webcamEnabled);
		f(&Preset::webcamDeviceId);
		f(&Preset::webcamWidth);
		f(&Preset::webcamHeight);
		f(&Preset::webcamFps);
		f(&Preset::webcamUseCustomFolder);
		f(&Preset::webcamFolder);
	} else if (page == QStringLiteral("Advanced")) {
		f(&Preset::gpuCompression);
		f(&Preset::frameRateMode);
		f(&Preset::videoBitrateKbps);
	}
}

// A small filled circle, for the "this page differs from the defaults" dot.
QPixmap changedDot()
{
	QPixmap pm(8, 8);
	pm.fill(Qt::transparent);
	QPainter p(&pm);
	p.setRenderHint(QPainter::Antialiasing, true);
	p.setPen(Qt::NoPen);
	p.setBrush(QColor(0x4c, 0x8b, 0xf5));
	p.drawEllipse(0, 0, 7, 7);
	return pm;
}

} // namespace

void PresetEditorDialog::applyFrom(const Preset &p)
{
	// The inverse of collectInto. Everything the dialog can edit, put back.
	nameEdit_->setText(QString::fromStdString(p.name));
	formatCombo_->setCurrentIndex(formatCombo_->findData(int(p.format)));
	{
		const int ci = codecCombo_->findData(int(p.codec));
		if (ci >= 0)
			codecCombo_->setCurrentIndex(ci);
	}
	frameRateModeCombo_->setCurrentIndex(frameRateModeCombo_->findData(int(p.frameRateMode)));
	fpsCombo_->setCurrentText(QString::number(p.fps));
	bitrateSpin_->setValue(p.videoBitrateKbps > 0 ? std::max(500, p.videoBitrateKbps) : 0);
	{
		const QSignalBlocker block(bitrateSlider_);
		bitrateSlider_->setValue(sliderPositionForBitrate(bitrateSpin_->value()));
	}
	folderEdit_->setText(QString::fromStdString(p.outputFolder));
	gpuCheck_->setChecked(p.gpuCompression);
	idleSpin_->setValue(p.idleTimeoutSeconds);
	{
		const int ci = countdownCombo_->findData(p.countdownSeconds);
		countdownCombo_->setCurrentIndex(ci >= 0 ? ci : 0);
	}
	minLengthSpin_->setValue(p.minRecordingSeconds);
	autoSplitCheck_->setChecked(p.autoSplit);
	autoSplitModeCombo_->setCurrentIndex(p.autoSplitMode == 1 ? 1 : 0);
	autoSplitMinutesSpin_->setValue(p.autoSplitMinutes);
	autoSplitSizeSpin_->setValue(p.autoSplitSizeMB);
	syncAutoSplitControls();
	borderCheck_->setChecked(p.showScreenBorder);
	borderColor_ = QColor(QString::fromStdString(p.screenBorderColor));
	setButtonColor(borderColorBtn_, borderColor_);
	borderThicknessSpin_->setValue(p.screenBorderThickness);
	regionHandleCheck_->setChecked(p.regionMoveHandle);
	guidesCheck_->setChecked(p.showGuides);
	for (int i = 0; i < guideKindChecks_.size(); ++i) {
		QSignalBlocker block(guideKindChecks_[i]);
		guideKindChecks_[i]->setChecked((p.guideKinds & guideKindInfo()[i].kind) != 0);
	}
	guideColor_ = QColor(QString::fromStdString(p.guideColor));
	if (!guideColor_.isValid())
		guideColor_ = QColor(255, 255, 255);
	setButtonColor(guideColorBtn_, guideColor_);
	guideOpacitySlider_->setValue(p.guideOpacityPct);
	guideThicknessSpin_->setValue(p.guideThickness);
	guidesShortcutEdit_->setKeySequence(QKeySequence(QString::fromStdString(p.guidesShortcut)));
	syncGuidesPreview();
	templateEdit_->setText(QString::fromStdString(p.filenameTemplate));
	driveLinkEdit_->setText(QString::fromStdString(p.googleDriveLink));

	audioPanel_->load(p.recordDesktopAudio, p.micDeviceIds, p.desktopVolume, p.micVolumes);
	{
		const int bi = audioBitrateCombo_->findData(p.audioBitrateKbps);
		if (bi >= 0)
			audioBitrateCombo_->setCurrentIndex(bi);
	}

	mouseCursorCheck_->setChecked(p.showMouseCursor);
	mouseAreaCheck_->setChecked(p.showMouseArea);
	highlightColor_ = QColor(QString::fromStdString(p.mouseHighlightColor));
	setButtonColor(highlightColorBtn_, highlightColor_);
	highlightSizeSlider_->setValue(p.mouseHighlightSize);
	mouseClicksCheck_->setChecked(p.recordMouseClicks);
	leftColor_ = QColor(QString::fromStdString(p.leftClickColor));
	setButtonColor(leftColorBtn_, leftColor_);
	rightColor_ = QColor(QString::fromStdString(p.rightClickColor));
	setButtonColor(rightColorBtn_, rightColor_);
	followCheck_->setChecked(p.followMouse);
	followPaddingSlider_->setValue(p.followPaddingPct);
	followSmoothSlider_->setValue(p.followSmoothness);
	followAxisCombo_->setCurrentIndex(std::clamp(p.followAxis, 0, 2));
	followProfileCombo_->setCurrentIndex(std::clamp(p.followProfile, 0, 4));
	followShortcutEdit_->setKeySequence(QKeySequence(QString::fromStdString(p.followShortcut)));
	multiAreaCheck_->setChecked(p.multiArea && !p.followMouse);
	multiAreaTransitionCombo_->setCurrentIndex(std::clamp(p.multiAreaTransition, 0, 1));
	multiAreaPanSlider_->setValue(std::clamp(p.multiAreaPanMs, 50, 3000));
	multiAreaHoverSlider_->setValue(std::clamp(p.multiAreaHoverMs, 0, 2000));
	multiAreaSpots_ = p.multiAreaSpots;
	updateMultiAreaCount();

	spotCheck_->setChecked(p.spotlightEnabled);
	spotStartOnCheck_->setChecked(p.spotlightStartOn);
	spotSizeSlider_->setValue(p.spotlightSize);
	spotDarkSlider_->setValue(p.spotlightDarkPct);
	spotRoundSlider_->setValue(p.spotlightRoundness);
	spotShortcutEdit_->setKeySequence(QKeySequence(QString::fromStdString(p.spotlightShortcut)));

	zoomCheck_->setChecked(p.zoomEnabled);
	zoomPercentSlider_->setValue(p.zoomPercent);
	zoomAnimSlider_->setValue(p.zoomAnimMs);
	zoomFollowSmoothSlider_->setValue(p.zoomFollowSmoothness);
	zoomFollowPadSlider_->setValue(p.zoomFollowPaddingPct);
	zoomFollowAxisCombo_->setCurrentIndex(std::clamp(p.zoomFollowAxis, 0, 2));
	zoomShortcutEdit_->setKeySequence(QKeySequence(QString::fromStdString(p.zoomShortcut)));

	webcamCheck_->setChecked(p.webcamEnabled);
	{
		const int di = webcamDeviceCombo_->findData(QString::fromStdString(p.webcamDeviceId));
		if (di >= 0)
			webcamDeviceCombo_->setCurrentIndex(di);
		const int ri = webcamResCombo_->findData(
			QStringLiteral("%1x%2").arg(p.webcamWidth).arg(p.webcamHeight));
		if (ri >= 0)
			webcamResCombo_->setCurrentIndex(ri);
	}
	webcamFpsCombo_->setCurrentText(QString::number(p.webcamFps));
	webcamCustomFolderCheck_->setChecked(p.webcamUseCustomFolder);
	webcamFolderEdit_->setText(QString::fromStdString(p.webcamFolder));
}

void PresetEditorDialog::resetCurrentPage()
{
	QListWidgetItem *cur = nav_ ? nav_->currentItem() : nullptr;
	if (!cur || !cur->data(Qt::UserRole).isValid())
		return;
	const QString page = cur->text();

	Preset now = original_;
	collectInto(now);
	// Defaults for this page only; everything else stays exactly as edited, so
	// this is a reset of one page and not of the preset.
	const Preset def = Preset::makeDefault(now.outputFolder);
	Preset next = now;
	forEachPageField(page, [&](auto member) { next.*member = def.*member; });
	if (next == now)
		return; // already at defaults
	applyFrom(next);
	refreshChangedMarks();
}

void PresetEditorDialog::refreshChangedMarks()
{
	if (!nav_)
		return;
	Preset now = original_;
	collectInto(now);
	const Preset def = Preset::makeDefault(now.outputFolder);
	static const QPixmap dot = changedDot();
	for (int i = 0; i < nav_->count(); ++i) {
		QListWidgetItem *item = nav_->item(i);
		if (!item->data(Qt::UserRole).isValid())
			continue;
		bool differs = false;
		forEachPageField(item->text(), [&](auto member) {
			if (now.*member != def.*member)
				differs = true;
		});
		item->setIcon(differs ? QIcon(dot) : QIcon());
	}
}

void PresetEditorDialog::applySearch(const QString &needle)
{
	const QString n = needle.trimmed().toLower();

	// Tinted rather than hidden. Visibility on these rows already has two
	// owners -- the capability table and the depends-on-a-checkbox rule -- and
	// a third would fight them: a search that "revealed" a Zoom slider while
	// Zoom is switched off would be showing a control that does nothing.
	int firstHit = -1;
	QSet<int> pagesWithHits;
	for (const SearchRow &r : searchRows_) {
		const bool hit = !n.isEmpty() && r.text.contains(n);
		r.row->setStyleSheet(hit ? QStringLiteral("background:#2a3550; border-radius:4px;")
					 : QString());
		if (hit) {
			pagesWithHits.insert(r.navIndex);
			if (firstHit < 0)
				firstHit = r.navIndex;
		}
	}

	for (int i = 0; i < nav_->count(); ++i) {
		QListWidgetItem *item = nav_->item(i);
		if (!item->data(Qt::UserRole).isValid()) {
			item->setHidden(!n.isEmpty()); // the Hotkeys gap, while filtering
			continue;
		}
		item->setHidden(!n.isEmpty() && !pagesWithHits.contains(i));
	}

	// Land on the first page that has a match, so one keystroke gets you there.
	if (firstHit >= 0 && nav_->currentRow() != firstHit)
		nav_->setCurrentRow(firstHit);
}

void PresetEditorDialog::showPage(const QString &title)
{
	if (!nav_)
		return;
	for (int i = 0; i < nav_->count(); ++i) {
		// Separator rows have no text and cannot be selected, so a lookup that
		// matched one would leave the dialog showing nothing.
		if (nav_->item(i)->data(Qt::UserRole).isValid() && nav_->item(i)->text() == title) {
			nav_->setCurrentRow(i);
			return;
		}
	}
}

void PresetEditorDialog::pickColor(QColor &target, QPushButton *button)
{
	// Live: these colours are the cursor highlight and the click rings, and the
	// preview beside the picker is the only place you can see whether the one
	// you are hovering actually reads against the footage.
	pickColorLive(this, QStringLiteral("Choose color"), target,
		      [this, &target, button](const QColor &c) {
			      target = c;
			      setButtonColor(button, c);
			      updateMousePreview();
			      syncGuidesPreview();
		      });
}

int PresetEditorDialog::guideKindsChecked() const
{
	int kinds = 0;
	for (int i = 0; i < guideKindChecks_.size(); ++i)
		if (guideKindChecks_[i]->isChecked())
			kinds |= guideKindInfo()[i].kind;
	return kinds;
}

void PresetEditorDialog::syncGuidesPreview()
{
	if (!guidesPreview_ || !guideOpacitySlider_ || !guideThicknessSpin_)
		return;
	GuideStyle s;
	s.kinds = guideKindsChecked();
	s.color = guideColor_;
	s.opacityPct = guideOpacitySlider_->value();
	s.thickness = guideThicknessSpin_->value();
	guidesPreview_->setStyle(s);
}

void PresetEditorDialog::syncZoomPreview()
{
	if (!zoomPreview_)
		return;
	ZoomParams zp;
	zp.percent = zoomPercentSlider_->value();
	zp.animMs = zoomAnimSlider_->value();
	zp.follow.smoothness = zoomFollowSmoothSlider_->value();
	zp.follow.paddingPct = zoomFollowPadSlider_->value();
	zp.follow.axis = FollowAxis(std::clamp(zoomFollowAxisCombo_->currentIndex(), 0, 2));
	zoomPreview_->configure(zp);
}

void PresetEditorDialog::syncSpotlightPreview()
{
	if (!spotPreview_)
		return;
	SpotlightParams sp;
	sp.sizePx = spotSizeSlider_->value();
	sp.darkPct = spotDarkSlider_->value();
	sp.roundnessPct = spotRoundSlider_->value();
	// Shown against the display this preset actually records, so "320 px" reads
	// as the fraction of the screen it will really be -- the same number is a
	// large patch on 1080p and a small one on 4K.
	spotPreview_->configure(sp, spotScreenW_);

}

void PresetEditorDialog::updateMousePreview()
{
	if (!mousePreview_)
		return;
	mousePreview_->configure(mouseAreaCheck_->isChecked(), highlightColor_, highlightSizeSlider_->value(),
				 mouseClicksCheck_->isChecked(), leftColor_, rightColor_);
}

void PresetEditorDialog::updateFilenamePreview()
{
	if (!templatePreview_)
		return;

	FileNameTemplate t;
	std::map<std::string, std::string> vars;
	vars["Preset"] = nameEdit_->text().trimmed().toStdString();
	vars["Resolution"] = "1920x1080"; // sample; the real size is known at record time
	QString fpsText = fpsCombo_->currentText().trimmed();
	if (fpsText.isEmpty())
		fpsText = QStringLiteral("30");
	vars["FPS"] = (fpsText + QStringLiteral("fps")).toStdString();
	vars["Codec"] = QString::fromUtf8(codecToString(VideoCodec(codecCombo_->currentData().toInt())))
				.toUpper()
				.toStdString();
	vars["Counter"] =
		QStringLiteral("%1").arg(result_.recordingCounter, 4, 10, QLatin1Char('0')).toStdString();

	const std::string base = t.expand(templateEdit_->text().toStdString(), vars);
	const auto fmt = RecordingFormat(formatCombo_->currentData().toInt());
	const QString ext = QString::fromUtf8(formatExtension(fmt));
	// Show the full destination path (middle-elided) so the folder is visible
	// too, not just the file name.
	QString full = QStringLiteral("%1.%2").arg(QString::fromStdString(base), ext);
	const QString folder = folderEdit_->text().trimmed();
	if (!folder.isEmpty())
		full = QDir::toNativeSeparators(QDir(folder).filePath(full));
	const QFontMetrics fm(templatePreview_->font());
	templatePreview_->setText(
		QStringLiteral("Preview: %1").arg(fm.elidedText(full, Qt::ElideMiddle, 460)));
	templatePreview_->setToolTip(full);
}

void PresetEditorDialog::browseFolder()
{
	const QString dir = QFileDialog::getExistingDirectory(this, QStringLiteral("Choose output folder"),
							      folderEdit_->text());
	if (!dir.isEmpty())
		folderEdit_->setText(dir);
}

void PresetEditorDialog::syncAutoSplitControls()
{
	const auto format = formatCombo_ ? RecordingFormat(formatCombo_->currentData().toInt()) : original_.format;
	const bool supported = modeHasVideo(mode_) && format != RecordingFormat::GIF;
	autoSplitCheck_->setEnabled(supported);
	autoSplitOptions_->setVisible(supported && autoSplitCheck_->isChecked());
	autoSplitMinutesRow_->setVisible(autoSplitModeCombo_->currentIndex() == 0);
	autoSplitSizeRow_->setVisible(autoSplitModeCombo_->currentIndex() == 1);
	autoSplitHelp_->setText(supported
		? QStringLiteral("Auto Split is saved with this profile. Parts split at video keyframes, so time and size "
				 "can exceed the limit. Paused time is excluded. A separate webcam recording stays in one file.")
		: QStringLiteral("Auto Split is available for MP4, MKV, MOV and AVI video recordings. "
				 "This profile's saved limits are kept while using GIF or Audio Only."));
}

void PresetEditorDialog::updateValidation()
{
	syncAutoSplitControls();
	const auto format = RecordingFormat(formatCombo_->currentData().toInt());
	const auto codec = VideoCodec(codecCombo_->currentData().toInt());
	const int kbps = bitrateSpin_->value();
	if (bitrateGuide_)
		bitrateGuide_->setText(recordingBitrateGuide(kbps));

	// GIF quietly overrides half this dialog, so the dialog stops offering the
	// parts it overrides. Hidden rather than greyed, which is what every other
	// inapplicable setting here now does -- and a page of live-looking controls
	// that silently do nothing is how "my settings don't work" reports happen.
	// The notes below still name each override, so the reason is on screen.
	const bool isGif = (format == RecordingFormat::GIF);
	const auto showRow = [](QWidget *row, bool on) {
		if (row)
			row->setVisible(on);
	};
	showRow(codecRow_, !isGif);
	showRow(gpuCompressionRow_, !isGif);
	showRow(bitrateRow_, !isGif);
	showRow(frameRateModeRow_, !isGif);
	showRow(audioSection_, !isGif);
	showRow(audioBitrateRow_, !isGif);
	if (audioGifNote_)
		audioGifNote_->setVisible(isGif);

	// Warnings, never refusals. Every one of these is a setting somebody might
	// mean on hardware this code cannot see, so the dialog says what it expects
	// to happen and lets the choice stand -- the one thing it will not do is
	// stay quiet and let the surprise arrive in the finished file.
	QStringList notes;
	if (isGif) {
		notes << QStringLiteral("GIF ignores codec and bitrate, caps at 15 fps, and cannot pause.");
	} else {
		if (format == RecordingFormat::AVI && codec != VideoCodec::H264)
			notes << QStringLiteral("AVI supports HEVC and AV1 poorly. MP4 or MKV is safer.");
		if (format == RecordingFormat::MP4 && codec == VideoCodec::HEVC)
			notes << QStringLiteral("HEVC in MP4 may not play everywhere. MKV is safest.");

		const int fps = fpsCombo_->currentText().toInt();
		if (fps > 60)
			notes << QStringLiteral("Above 60 fps, screen capture drops frames on most machines.");
		if (fps > 0 && fps < 10)
			notes << QStringLiteral("Below 10 fps the recording will look like a slideshow.");

		if (kbps > 60000)
			notes << QStringLiteral("Above 60 Mbps creates very large files; reserve it for demanding high-resolution or high-frame-rate recordings.");
		else if (kbps > 0 && kbps < 2000)
			notes << QStringLiteral("Under 2 Mbps, small text and fast motion may lose detail. Check a short sample recording.");
	}
	const QString msg = notes.join(QLatin1Char('\n'));
	validationLabel_->setText(msg);
	validationLabel_->setVisible(!msg.isEmpty());
}

bool PresetEditorDialog::resolveShortcutConflicts()
{
	struct Row {
		const char *id;
		const char *label;
		QKeySequenceEdit *edit;
	};
	const Row rows[] = {
		{"record", "Start / stop recording", recordKeyEdit_},
		{"pause", "Pause / resume", pauseKeyEdit_},
		{"zoom", "Zoom in / out", zoomShortcutEdit_},
		{"spotlight", "Spotlight on / off", spotShortcutEdit_},
		{"follow", "Follow Mouse on / off", followShortcutEdit_},
		{"guides", "Guides on / off", guidesShortcutEdit_},
	};

	QVector<ShortcutBinding> bindings;
	for (const Row &r : rows) {
		if (!r.edit)
			continue;
		bindings.append({QString::fromLatin1(r.id), QString::fromLatin1(r.label),
				 r.edit->keySequence()});
	}
	if (!hasShortcutConflict(bindings))
		return true;

	ShortcutConflictDialog dlg(bindings, QSet<QString>(), this);
	if (dlg.exec() != QDialog::Accepted)
		return false; // cancelled: nothing saved, nothing changed

	// Write the resolution back into the editors rather than straight into the
	// result, so what the user ends up with is visible on the page they came
	// from -- and so a later validation failure does not silently discard it.
	const QVector<ShortcutBinding> fixed = dlg.result();
	for (const ShortcutBinding &b : fixed)
		for (const Row &r : rows)
			if (r.edit && b.id == QLatin1String(r.id))
				r.edit->setKeySequence(b.key);
	return true;
}

void PresetEditorDialog::collectInto(Preset &out) const
{
	// Every widget on every page, written into `out`. Split out of accept()
	// so Cancel can build the same thing and compare: the only honest way to
	// answer "did anything change?" is to collect it and look.
	out.name = nameEdit_->text().trimmed().toStdString();
	out.format = RecordingFormat(formatCombo_->currentData().toInt());
	out.codec = VideoCodec(codecCombo_->currentData().toInt());
	out.frameRateMode = FrameRateMode(frameRateModeCombo_->currentData().toInt());
	out.fps = qMax(1, fpsCombo_->currentText().toInt());
	out.videoBitrateKbps = bitrateSpin_->value();

	// Hotkeys are app-wide QSettings, written on OK like everything else here
	// (Cancel leaves them untouched). Empty means "back to the default".
	{
		QSettings hk(QStringLiteral("Harpia"), QStringLiteral("Recorder"));
		const QString rec = recordKeyEdit_->keySequence().toString();
		const QString pause = pauseKeyEdit_->keySequence().toString();
		hk.setValue(QStringLiteral("hotkeys/record"),
			    rec.isEmpty() ? QStringLiteral("F9") : rec);
		hk.setValue(QStringLiteral("hotkeys/pause"),
			    pause.isEmpty() ? QStringLiteral("F10") : pause);
	}

	out.outputFolder = folderEdit_->text().trimmed().toStdString();
	// monitorIndex and captureMode are intentionally not edited here — the main
	// window owns both (its display and capture combos write through).
	out.gpuCompression = gpuCheck_->isChecked();
	out.idleTimeoutSeconds = idleSpin_->value();
	out.countdownSeconds = countdownCombo_->currentData().toInt();
	out.minRecordingSeconds = minLengthSpin_->value();
	out.autoSplit = autoSplitCheck_->isChecked();
	out.autoSplitMode = autoSplitModeCombo_->currentIndex();
	out.autoSplitMinutes = autoSplitMinutesSpin_->value();
	out.autoSplitSizeMB = autoSplitSizeSpin_->value();
	out.showScreenBorder = borderCheck_->isChecked();
	out.screenBorderColor = borderColor_.name().toStdString();
	out.screenBorderThickness = borderThicknessSpin_->value();
	out.regionMoveHandle = regionHandleCheck_->isChecked();
	out.showGuides = guidesCheck_->isChecked();
	out.guideKinds = guideKindsChecked();
	out.guideColor = guideColor_.name().toStdString();
	out.guideOpacityPct = guideOpacitySlider_->value();
	out.guideThickness = guideThicknessSpin_->value();
	out.guidesShortcut = guidesShortcutEdit_->keySequence().toString().toStdString();
	out.filenameTemplate = templateEdit_->text().trimmed().toStdString();
	// An empty template would expand to an extension-only (hidden) filename
	// like ".mp4" — restore the default naming instead of saving it.
	if (out.filenameTemplate.empty())
		out.filenameTemplate = Preset::makeDefault("").filenameTemplate;

	out.googleDriveLink = driveLinkEdit_->text().trimmed().toStdString();

	out.recordDesktopAudio = audioPanel_->desktopOn();
	out.audioBitrateKbps = audioBitrateCombo_->currentData().toInt();
	// Volumes come back too. They were stored in the preset all along and could
	// only be changed from the main window, so opening this dialog and saving
	// used to be able to leave them behind.
	out.micDeviceIds = audioPanel_->enabledMicIds();
	out.desktopVolume = audioPanel_->desktopVolume();
	out.micVolumes = audioPanel_->micVolumes();

	out.showMouseCursor = mouseCursorCheck_->isChecked();
	out.showMouseArea = mouseAreaCheck_->isChecked();
	out.mouseHighlightColor = highlightColor_.name().toStdString();
	out.mouseHighlightSize = highlightSizeSlider_->value();
	out.recordMouseClicks = mouseClicksCheck_->isChecked();
	out.leftClickColor = leftColor_.name().toStdString();
	out.rightClickColor = rightColor_.name().toStdString();
	out.followMouse = followCheck_->isChecked();
	out.followPaddingPct = followPaddingSlider_->value();
	out.followSmoothness = followSmoothSlider_->value();
	out.followAxis = followAxisCombo_->currentIndex();
	out.followProfile = followProfileCombo_->currentIndex();
	out.followShortcut = followShortcutEdit_->keySequence().toString().toStdString();
	out.multiArea = multiAreaCheck_->isChecked();
	if (out.multiArea)
		out.followMouse = false;
	out.multiAreaTransition = multiAreaTransitionCombo_->currentIndex();
	out.multiAreaPanMs = multiAreaPanSlider_->value();
	out.multiAreaHoverMs = multiAreaHoverSlider_->value();
	out.multiAreaSpots = multiAreaSpots_;

	out.spotlightEnabled = spotCheck_->isChecked();
	out.spotlightStartOn = spotStartOnCheck_->isChecked();
	out.spotlightSize = spotSizeSlider_->value();
	out.spotlightDarkPct = spotDarkSlider_->value();
	out.spotlightRoundness = spotRoundSlider_->value();
	// Same rule as the zoom key: an empty sequence means "no shortcut", not
	// "put the default back".
	out.spotlightShortcut = spotShortcutEdit_->keySequence().toString().toStdString();

	out.zoomEnabled = zoomCheck_->isChecked();
	out.zoomPercent = zoomPercentSlider_->value();
	out.zoomAnimMs = zoomAnimSlider_->value();
	out.zoomFollowSmoothness = zoomFollowSmoothSlider_->value();
	out.zoomFollowPaddingPct = zoomFollowPadSlider_->value();
	out.zoomFollowAxis = zoomFollowAxisCombo_->currentIndex();
	// An empty shortcut means "no zoom hotkey" rather than a broken one -- the
	// main window simply registers nothing, and the feature is unreachable
	// until a key is set. Better than silently reinstating the default the user
	// just cleared.
	out.zoomShortcut = zoomShortcutEdit_->keySequence().toString().toStdString();

	out.webcamEnabled = webcamCheck_->isChecked();
	out.webcamDeviceId = webcamDeviceCombo_->currentData().toString().toStdString();
	{
		const QStringList wh = webcamResCombo_->currentData().toString().split(QLatin1Char('x'));
		out.webcamWidth = wh.value(0).toInt();
		out.webcamHeight = wh.value(1).toInt();
	}
	out.webcamFps = qMax(1, webcamFpsCombo_->currentText().toInt());
	out.webcamUseCustomFolder = webcamCustomFolderCheck_->isChecked();
	out.webcamFolder = webcamFolderEdit_->text().trimmed().toStdString();
}

// Both ways out remember the window, so it does not matter which was pressed.
void PresetEditorDialog::rememberGeometry() const
{
	QSettings ui(QStringLiteral("Harpia"), QStringLiteral("Recorder"));
	ui.setValue(QStringLiteral("presetEditor/size"), size());
	if (QListWidgetItem *cur = nav_ ? nav_->currentItem() : nullptr)
		if (cur->data(Qt::UserRole).isValid())
			ui.setValue(QStringLiteral("presetEditor/page"), cur->text());
}

void PresetEditorDialog::reject()
{
	rememberGeometry();
	// Cancel used to throw the whole edit away without a word -- the only
	// destructive action in the app that did not ask. It still does not ask
	// when there is nothing to lose, which is most of the time: the dialog is
	// opened to look at something far more often than to change it.
	Preset edited = original_;
	collectInto(edited);
	if (edited != original_) {
		const auto btn = QMessageBox::question(
			this, windowTitle(),
			QStringLiteral("Discard the changes to this preset?"),
			QMessageBox::Discard | QMessageBox::Cancel, QMessageBox::Cancel);
		if (btn != QMessageBox::Discard)
			return;
	}
	QDialog::reject();
}

void PresetEditorDialog::accept()
{
	rememberGeometry();
	const QString name = nameEdit_->text().trimmed();
	if (name.isEmpty()) {
		QMessageBox::warning(this, windowTitle(), QStringLiteral("Please enter a preset name."));
		return;
	}
	if (folderEdit_->text().trimmed().isEmpty()) {
		QMessageBox::warning(this, windowTitle(), QStringLiteral("Please choose an output folder."));
		return;
	}
	// "Custom folder" ticked with no folder chosen used to fall back to the
	// screen folder SILENTLY -- the checkbox said one thing and the files did
	// another. Make it a decision here instead of a surprise later.
	if (webcamCheck_ && webcamCheck_->isChecked() && webcamCustomFolderCheck_ &&
	    webcamCustomFolderCheck_->isChecked() && webcamFolderEdit_->text().trimmed().isEmpty()) {
		QMessageBox::warning(this, windowTitle(),
				     QStringLiteral("Webcam \"custom folder\" is ticked but no folder is "
						    "chosen.\n\nPick a folder, or untick it to save the "
						    "webcam beside the screen recording."));
		return;
	}
	// Four keyboard shortcuts are reachable from this dialog -- Start/stop and
	// Pause from the Hotkeys page, Zoom and Spotlight from their own -- and two
	// of them landing on the same key is the sort of thing nothing ever reports:
	// the second feature just never fires. So it is settled here, before
	// anything is written, and there is no way through that leaves a duplicate.
	//
	// Checked whether or not the feature is switched ON. A key stored against a
	// disabled Zoom is not live today, but the moment the box is ticked it is --
	// and being told about the clash at that point, in a different session, with
	// no idea which of the two was set first, is exactly the confusion this is
	// meant to prevent.
	if (!resolveShortcutConflicts())
		return;
	{
		// Catch a typo'd folder here instead of at record time.
		const QString folder = folderEdit_->text().trimmed();
		if (!QDir(folder).exists()) {
			const auto btn = QMessageBox::question(
				this, windowTitle(),
				QStringLiteral("The output folder does not exist:\n%1\n\nCreate it?").arg(folder),
				QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Yes);
			if (btn != QMessageBox::Yes)
				return;
			if (!QDir().mkpath(folder)) {
				QMessageBox::warning(this, windowTitle(),
						     QStringLiteral("Could not create the folder."));
				return;
			}
		}
	}

	collectInto(result_);

	QDialog::accept();
}

void PresetEditorDialog::updateMultiAreaCount()
{
	if (!multiAreaCountLabel_)
		return;
	const int n = 1 + int(multiAreaSpots_.size());
	// -1 is the region's own monitor, so it counts with the region.
	std::set<int> monitors{-1};
	for (const MultiAreaSpot &sp : multiAreaSpots_)
		monitors.insert(sp.monitor == result_.monitorIndex ? -1 : sp.monitor);
	const int m = int(monitors.size());
	multiAreaCountLabel_->setText(n == 1 ? QStringLiteral("1 area (just the region) — arrange more on the desktop")
				      : m > 1 ? QStringLiteral("%1 areas on %2 monitors").arg(n).arg(m)
					      : QStringLiteral("%1 areas laid out").arg(n));
	multiAreaClearBtn_->setEnabled(n > 1);
}

void PresetEditorDialog::syncRegionMoveCombo()
{
	if (!regionMoveCombo_)
		return;
	const int i = followCheck_->isChecked() ? 1 : multiAreaCheck_->isChecked() ? 2 : 0;
	if (regionMoveCombo_->currentIndex() != i) {
		const QSignalBlocker block(regionMoveCombo_);
		regionMoveCombo_->setCurrentIndex(i);
	}
}

} // namespace harpia
