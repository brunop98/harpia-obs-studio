#include "ExportOptionsDialog.hpp"
#include "VariationSampling.hpp"
#include "timeline/SparkLimits.hpp"
#include "timeline/SeparateClips.hpp"
#include "BatchExport.hpp"
#include "CoverArt.hpp"
#include "EditorFileDialog.hpp"

#include "ExportEstimate.hpp"
#include "../ui/InfoHint.hpp"
#include "../ui/UiText.hpp"

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QTabWidget>
#include <QTableWidget>
#include <QHeaderView>
#include <QSignalBlocker>
#include <QListWidget>
#include <QDir>
#include <QFileDialog>
#include <QFormLayout>
#include <QFrame>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPixmap>
#include <QPushButton>
#include <QSettings>
#include <QShortcut>
#include <QSlider>
#include <QSpinBox>
#include <QScrollArea>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>

namespace harpia {
namespace {

// Everything the dialog remembers between exports. Not the file NAME -- that
// belongs to the clip -- but every setting that describes how you like your
// output, because re-picking 720p and 15 fps on every export is most of the
// tedium the old dialog had.
constexpr char kGroup[] = "export/";

// The quality slider runs 0..100 left-to-right (smaller file -> better quality)
// and maps onto CRF backwards, because CRF counts the other way.
//
// The top of the range is CRF 0, which for x264 is mathematically lossless --
// the decoded output is bit-identical to what went in. It used to stop at 16,
// which is excellent and still not what someone asking for "maximum" means.
// 16 now sits around 88 on the slider, so the everyday range is unchanged and
// the last stretch is the expensive part.
constexpr int kCrfWorst = 30;
constexpr int kCrfBest = 0;

// What a fresh install exports at. Deliberately near the top of the range:
// people notice a soft export immediately and a large file only later, and the
// slider is right there for anyone who wants the other trade.
//
// CRF 12 rather than 0: 0 is mathematically lossless and runs to hundreds of
// megabytes a minute, which is a surprise, not a default. 12 is visually
// indistinguishable from the source on everything short of a frame-by-frame
// comparison.
constexpr int kDefaultCrf = 12;
constexpr auto kDefaultEffort = ClipExporter::Options::Effort::Best;
// 4:4:4 is NOT defaulted on, and that is not timidity. It is H.264 High 4:4:4
// Predictive: browsers, phones and QuickTime will not play it. A default that
// produces the best-looking file nobody can open is not the best default.
constexpr bool kDefaultChroma444 = false;
int crfForSlider(int v)
{
	const double t = std::clamp(v, 0, 100) / 100.0;
	return int(std::lround(kCrfWorst + t * (kCrfBest - kCrfWorst)));
}
int sliderForCrf(int crf)
{
	const double t = double(kCrfWorst - crf) / double(kCrfWorst - kCrfBest);
	return int(std::lround(std::clamp(t, 0.0, 1.0) * 100.0));
}

// What a CRF actually means, in the words people use for it. A bare number is
// meaningless to anyone who has not encoded video before, and the two ends in
// particular need saying: 0 is lossless and enormous, 30 is visibly rough.
QString qualityWord(int crf)
{
	if (crf <= 0)
		return QStringLiteral("Lossless");
	if (crf <= 12)
		return QStringLiteral("Maximum");
	if (crf <= 17)
		return QStringLiteral("Very high");
	if (crf <= 21)
		return QStringLiteral("High");
	if (crf <= 25)
		return QStringLiteral("Good");
	return QStringLiteral("Draft");
}

QString formatName(ClipExporter::Format f)
{
	switch (f) {
	case ClipExporter::Format::Gif: return QStringLiteral("GIF");
	case ClipExporter::Format::Mkv: return QStringLiteral("MKV");
	case ClipExporter::Format::Mov: return QStringLiteral("MOV");
	case ClipExporter::Format::WebM: return QStringLiteral("WebM");
	default: return QStringLiteral("MP4");
	}
}

} // namespace

ExportOptionsDialog::ExportOptionsDialog(const Context &ctx, QWidget *parent)
	: QDialog(parent), ctx_(ctx)
{
	setWindowTitle(ctx_.editDefaults ? QStringLiteral("Export defaults")
				       : ctx_.separateClips.isEmpty() ? QStringLiteral("Export clip")
								     : QStringLiteral("Export clips separately"));
	setModal(true);

	auto *root = new QVBoxLayout(this);
	// The choices and the summary live on one page. With cuts on offer that
	// page becomes the first tab, "Single video", beside "Batch".
	auto *single = new QWidget(this);
	auto *columns = new QHBoxLayout(single);
	columns->setContentsMargins(0, 0, 0, 0);
	if (ctx_.batchCuts.isEmpty() && !hasVariations() && !ctx_.allowSpark) {
		root->addWidget(single);
	} else {
		tabs_ = new QTabWidget(this);
		tabs_->addTab(single, QStringLiteral("Single video"));
		if (!ctx_.batchCuts.isEmpty() || hasVariations()) {
			buildBatchTab();
		}
		if (ctx_.allowSpark)
			buildSparkTab();
		root->addWidget(tabs_);
	}

	// ---- Left: the choices ------------------------------------------------
	auto *left = new QVBoxLayout;
	columns->addLayout(left, 3);
	auto *form = new QFormLayout;
	form->setLabelAlignment(Qt::AlignLeft);
	left->addLayout(form);

	// ---- What to export ---------------------------------------------------
	// First, because it changes what every row below is describing. Only shown
	// when the caller actually has a range on offer.
	if (ctx_.rangeSeconds > 0.0) {
		scopeCombo_ = new QComboBox(this);
		scopeCombo_->addItem(QStringLiteral("Whole timeline  (%1 s)")
					     .arg(ctx_.seconds, 0, 'f', 1),
				     0);
		scopeCombo_->addItem(ctx_.rangeLabel.isEmpty()
					     ? QStringLiteral("Selection  (%1 s)")
							.arg(ctx_.rangeSeconds, 0, 'f', 1)
					     : ctx_.rangeLabel,
				     1);
		scopeCombo_->setCurrentIndex(ctx_.rangeDefault ? 1 : 0);
		scopeCombo_->setToolTip(QStringLiteral(
			"Export only part of the timeline. Everything on every track inside that "
			"stretch comes along — it is the same render, just a shorter window of it."));
		form->addRow(QStringLiteral("Export"), scopeCombo_);
	}

	nameEdit_ = new QLineEdit(this);
	nameEdit_->setObjectName(QStringLiteral("exportBaseName"));
	nameEdit_->setText(exportRange() && !ctx_.rangeName.isEmpty() ? ctx_.rangeName
								     : ctx_.defaultName);
	nameEdit_->setPlaceholderText(QStringLiteral("Output file name"));
	if (ctx_.editDefaults)
		nameEdit_->hide();
	else
		form->addRow(ctx_.separateClips.isEmpty() ? QStringLiteral("File name")
						       : QStringLiteral("Shared clip name"), nameEdit_);

	// Where it lands. The old dialog wrote silently beside the SOURCE file,
	// which is not where anyone keeps their exports and was nowhere on screen.
	auto *folderRow = new QWidget(this);
	auto *fl = new QHBoxLayout(folderRow);
	fl->setContentsMargins(0, 0, 0, 0);
	folderEdit_ = new QLineEdit(QDir::toNativeSeparators(ctx_.defaultFolder), folderRow);
	folderEdit_->setObjectName(QStringLiteral("exportFolder"));
	fl->addWidget(folderEdit_, 1);
	auto *browse = new QPushButton(QStringLiteral("Browse…"), folderRow);
	connect(browse, &QPushButton::clicked, this, &ExportOptionsDialog::browseFolder);
	fl->addWidget(browse);
	form->addRow(QStringLiteral("Save to"), folderRow);

	formatCombo_ = new QComboBox(this);
	if (ctx_.allowGif)
		formatCombo_->addItem(QStringLiteral("GIF (animated)"), int(ClipExporter::Format::Gif));
	formatCombo_->addItem(QStringLiteral("MP4 (H.264)"), int(ClipExporter::Format::Mp4));
	formatCombo_->addItem(QStringLiteral("MKV (H.264)"), int(ClipExporter::Format::Mkv));
	formatCombo_->addItem(QStringLiteral("MOV (H.264)"), int(ClipExporter::Format::Mov));
	if (ClipExporter::webmAvailable())
		formatCombo_->addItem(QStringLiteral("WebM (VP9)"), int(ClipExporter::Format::WebM));
	if (!ctx_.separateClips.isEmpty())
		formatCombo_->setCurrentIndex(formatCombo_->findData(int(ClipExporter::Format::Mp4)));
	form->addRow(QStringLiteral("Format"), formatCombo_);

	// Resolution presets, built from the SOURCE: offering 1080p for a 720p clip
	// would be an upscale nobody asked for, so anything taller than the source
	// is left out rather than shown and silently ignored.
	resCombo_ = new QComboBox(this);
	resCombo_->setObjectName(QStringLiteral("exportResolution"));
	const QSize src = ctx_.sourceSize;
	resCombo_->addItem(src.isValid()
				   ? QStringLiteral("Original (%1×%2)").arg(src.width()).arg(src.height())
				   : QStringLiteral("Original"),
			   0);
	if (src.isValid()) {
		for (int h : {1080, 720, 480, 360}) {
			if (h >= src.height())
				continue;
			const int w = int(std::lround(double(src.width()) * h / src.height())) & ~1;
			resCombo_->addItem(QStringLiteral("%1p  (%2×%3)").arg(h).arg(w).arg(h),
					   h);
		}
	}
	resCombo_->addItem(QStringLiteral("Custom…"), -1);
	form->addRow(QStringLiteral("Resolution"), resCombo_);

	customRow_ = new QWidget(this);
	auto *cl = new QHBoxLayout(customRow_);
	cl->setContentsMargins(0, 0, 0, 0);
	customW_ = new QSpinBox(customRow_);
	customW_->setObjectName(QStringLiteral("exportWidth"));
	customW_->setRange(16, 7680);
	customW_->setSingleStep(2);
	customW_->setValue(src.isValid() ? src.width() : 1920);
	customH_ = new QSpinBox(customRow_);
	customH_->setObjectName(QStringLiteral("exportHeight"));
	customH_->setRange(16, 4320);
	customH_->setSingleStep(2);
	customH_->setValue(src.isValid() ? src.height() : 1080);
	cl->addWidget(customW_);
	cl->addWidget(new QLabel(QStringLiteral("×"), customRow_));
	cl->addWidget(customH_);
	cl->addStretch(1);
	form->addRow(QString(), customRow_);

	// ---- Video-only -------------------------------------------------------
	videoRow_ = new QWidget(this);
	auto *vform = new QFormLayout(videoRow_);
	vform->setContentsMargins(0, 0, 0, 0);

	// Original follows the project; explicit rates stay available across
	// projects. A higher output rate can retain more of a sped-up clip's source
	// frames even when the project's original frame rate is lower.
	fpsCombo_ = new QComboBox(videoRow_);
	fpsCombo_->setObjectName(QStringLiteral("exportFps"));
	fpsCombo_->addItem(QStringLiteral("Original (%1 fps)").arg(ctx_.fps, 0, 'g', 4), 0.0);
	for (const double r : {120.0, 60.0, 60000.0 / 1001.0, 50.0, 30.0, 30000.0 / 1001.0, 25.0, 24.0,
			       24000.0 / 1001.0, 15.0}) {
		fpsCombo_->addItem(QStringLiteral("%1 fps").arg(r, 0, 'g', 4), r);
	}
	fpsCombo_->setToolTip(QStringLiteral(
		"Sets a constant frame rate for the exported video. Higher rates can retain more "
		"source frames in sped-up clips; lower rates skip frames. Footage with fewer "
		"frames holds existing frames when needed. No interpolated frames are generated."));
	vform->addRow(QStringLiteral("Frame rate"), fpsCombo_);
	auto *qrow = new QWidget(videoRow_);
	auto *ql = new QHBoxLayout(qrow);
	ql->setContentsMargins(0, 0, 0, 0);
	qualitySlider_ = new QSlider(Qt::Horizontal, qrow);
	qualitySlider_->setObjectName(QStringLiteral("exportQuality"));
	qualitySlider_->setRange(0, 100);
	qualitySlider_->setValue(sliderForCrf(kDefaultCrf));
	ql->addWidget(qualitySlider_, 1);
	qualityLabel_ = new QLabel(qrow);
	qualityLabel_->setMinimumWidth(70);
	ql->addWidget(qualityLabel_);
	vform->addRow(QStringLiteral("Quality"), qrow);
	auto *hint = new QLabel(QStringLiteral("Smaller file  ←→  Better quality"), videoRow_);
	hint->setStyleSheet(QStringLiteral("color:#9a9fa8;"));
	vform->addRow(QString(), hint);

	// The other half of "quality", and the one that was hard-coded. CRF asks
	// for a quality; this decides how hard the encoder may work to reach it.
	effortCombo_ = new QComboBox(videoRow_);
	effortCombo_->addItem(QStringLiteral("Faster encode"),
			      int(ClipExporter::Options::Effort::Fast));
	effortCombo_->addItem(QStringLiteral("Balanced"),
			      int(ClipExporter::Options::Effort::Balanced));
	effortCombo_->addItem(QStringLiteral("Best quality (slowest)"),
			      int(ClipExporter::Options::Effort::Best));
	// Best, not Balanced. An export is not a live capture: there is no deadline
	// to miss, and the slower preset is free detail.
	effortCombo_->setCurrentIndex(effortCombo_->findData(int(kDefaultEffort)));
	effortCombo_->setToolTip(QStringLiteral(
		"How long the encoder may spend. Exports used to be pinned to a LIVE preset, "
		"which exists so an encoder can keep up with a real-time capture — an export "
		"has no such deadline, and a slower preset finds more detail at the same "
		"quality setting."));
	vform->addRow(QStringLiteral("Encoder effort"), effortCombo_);

	chroma444Check_ = new QCheckBox(QStringLiteral("Full colour detail (4:4:4)"), videoRow_);
	chroma444Check_->setToolTip(QStringLiteral(
		"Normal video stores one colour sample per 2×2 block of pixels. That is "
		"invisible on camera footage and very visible on coloured text, thin lines "
		"and hard graphic edges — which is most of a screen recording.\n\n"
		"Bigger files, and not every player or website accepts it."));
	vform->addRow(QString(), chroma444Check_);
	audioCheck_ = new QCheckBox(QStringLiteral("Keep audio"), videoRow_);
	audioCheck_->setChecked(true);
	audioCheck_->setEnabled(ctx_.canKeepAudio);
	audioCheck_->setToolTip(
		QStringLiteral("Keep the source audio, if the clip has any. WebM is written "
			       "silent by this exporter either way."));
	vform->addRow(QString(), audioCheck_);
	left->addWidget(videoRow_);

	// ---- GIF-only ---------------------------------------------------------
	gifRow_ = new QWidget(this);
	auto *gform = new QFormLayout(gifRow_);
	gform->setContentsMargins(0, 0, 0, 0);
	gifFpsSpin_ = new QSpinBox(gifRow_);
	gifFpsSpin_->setRange(1, 50);
	gifFpsSpin_->setValue(15);
	gifFpsSpin_->setSuffix(QStringLiteral(" fps"));
	gform->addRow(QStringLiteral("Frame rate"), gifFpsSpin_);
	gifColorsCombo_ = new QComboBox(gifRow_);
	for (int c : {256, 128, 64, 32, 16, 8})
		gifColorsCombo_->addItem(QString::number(c), c);
	gifColorsCombo_->setToolTip(QStringLiteral(
		"Palette size. Fewer colours makes a markedly smaller file and shows banding "
		"on gradients."));
	gform->addRow(QStringLiteral("Colors"), gifColorsCombo_);
	gifDitherCheck_ = new QCheckBox(QStringLiteral("Dithering"), gifRow_);
	gifDitherCheck_->setChecked(true);
	gifDitherCheck_->setToolTip(QStringLiteral(
		"Scatters pixels to fake colours the palette lacks. Better on photos and "
		"gradients; off is smaller and cleaner on flat UI."));
	gform->addRow(QString(), gifDitherCheck_);
	gifLoopCheck_ = new QCheckBox(QStringLiteral("Loop forever"), gifRow_);
	gifLoopCheck_->setChecked(true);
	gform->addRow(QString(), gifLoopCheck_);
	left->addWidget(gifRow_);
	left->addStretch(1);

	// ---- Right: what is about to be written -------------------------------
	auto *rightBox = new QGroupBox(QStringLiteral("Output"), this);
	auto *rl = new QVBoxLayout(rightBox);
	if (!ctx_.previewFrame.isNull()) {
		auto *thumb = new QLabel(rightBox);
		thumb->setPixmap(QPixmap::fromImage(ctx_.previewFrame)
					 .scaled(200, 120, Qt::KeepAspectRatio,
						 Qt::SmoothTransformation));
		thumb->setAlignment(Qt::AlignCenter);
		thumb->setFrameShape(QFrame::StyledPanel);
		rl->addWidget(thumb);
	}
	summary_ = new QLabel(rightBox);
	summary_->setTextFormat(Qt::PlainText);
	summary_->setAlignment(Qt::AlignLeft | Qt::AlignTop);
	rl->addWidget(summary_);
	if (!ctx_.separateClips.isEmpty())
		buildSeparateNames(rl);
	rl->addStretch(1);
	auto *sizeCap = new QLabel(QStringLiteral("Estimated size"), rightBox);
	sizeCap->setStyleSheet(QStringLiteral("color:#9a9fa8;"));
	rl->addWidget(sizeCap);
	sizeValue_ = new QLabel(rightBox);
	{
		QFont f = sizeValue_->font();
		f.setPointSizeF(f.pointSizeF() * 1.5);
		f.setBold(true);
		sizeValue_->setFont(f);
	}
	// Said once, here, rather than implied by a number that looks exact. Both
	// encoders are constant-QUALITY: the same settings on a static screen
	// recording and on handheld footage differ by more than 10x.
	sizeValue_->setToolTip(QStringLiteral(
		"An estimate from the resolution, frame rate and quality. Both encoders "
		"spend whatever bits the picture needs, so busy footage comes out larger "
		"than this and a static screen recording much smaller."));
	rl->addWidget(sizeValue_);
	rightBox->setMinimumWidth(ctx_.separateClips.isEmpty() ? 220 : 620);
	columns->addWidget(rightBox, 2);
	if (ctx_.editDefaults)
		rightBox->hide();

	// ---- Buttons ----------------------------------------------------------
	// Cancel on the left, the action on the right, and the action says what it
	// will do -- "Export GIF" rather than a bare "Export" you have to scroll up
	// to interpret.
	auto *buttons = new QDialogButtonBox(this);
	buttons->addButton(QDialogButtonBox::Cancel);
	exportBtn_ = buttons->addButton(QStringLiteral("Export"), QDialogButtonBox::AcceptRole);
	exportBtn_->setDefault(true);
	connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
	connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
	root->addWidget(buttons);

	// Enter and Esc come free with QDialog; Ctrl+S is the one people try.
	auto *save = new QShortcut(QKeySequence::Save, this);
	connect(save, &QShortcut::activated, this, &QDialog::accept);

	loadRemembered();

	connect(formatCombo_, &QComboBox::currentIndexChanged, this,
		&ExportOptionsDialog::onFormatChanged);
	if (scopeCombo_)
		connect(scopeCombo_, &QComboBox::currentIndexChanged, this,
			&ExportOptionsDialog::onScopeChanged);
	connect(resCombo_, &QComboBox::currentIndexChanged, this, &ExportOptionsDialog::refresh);
	connect(fpsCombo_, &QComboBox::currentIndexChanged, this, &ExportOptionsDialog::refresh);
	connect(customW_, &QSpinBox::valueChanged, this, &ExportOptionsDialog::refresh);
	connect(customH_, &QSpinBox::valueChanged, this, &ExportOptionsDialog::refresh);
	connect(qualitySlider_, &QSlider::valueChanged, this, &ExportOptionsDialog::refresh);
	connect(effortCombo_, &QComboBox::currentIndexChanged, this, &ExportOptionsDialog::refresh);
	connect(chroma444Check_, &QCheckBox::toggled, this, &ExportOptionsDialog::refresh);
	connect(audioCheck_, &QCheckBox::toggled, this, &ExportOptionsDialog::refresh);
	connect(gifFpsSpin_, &QSpinBox::valueChanged, this, &ExportOptionsDialog::refresh);
	connect(gifColorsCombo_, &QComboBox::currentIndexChanged, this,
		&ExportOptionsDialog::refresh);
	connect(gifDitherCheck_, &QCheckBox::toggled, this, &ExportOptionsDialog::refresh);
	if (!ctx_.editDefaults && !ctx_.exportSettings)
		connect(this, &QDialog::accepted, this, &ExportOptionsDialog::saveRemembered);
	if (tabs_) {
		connect(tabs_, &QTabWidget::currentChanged, this, &ExportOptionsDialog::refresh);
		if (batchList_) {
			connect(batchList_, &QListWidget::itemChanged, this, &ExportOptionsDialog::refresh);
			connect(batchPrefix_, &QLineEdit::textChanged, this, &ExportOptionsDialog::refresh);
		}
	}

	onFormatChanged();
	if (separateTable_) {
		connect(nameEdit_, &QLineEdit::textChanged, this, [this]() { updateSeparateNames(); refresh(); });
		connect(separateTable_, &QTableWidget::itemChanged, this, [this](QTableWidgetItem *item) {
			if (item->column() == 3) {
				const QSignalBlocker block(separateTable_);
				item->setData(Qt::UserRole, true);
			}
			refresh();
		});
		setMinimumSize(1120, 700);
	} else {
		setMinimumWidth(600);
	}
}

void ExportOptionsDialog::browseFolder()
{
	const QString d = editor_dialogs::getExistingDirectory(this, QStringLiteral("Export to"),
							    folderEdit_->text());
	if (!d.isEmpty())
		folderEdit_->setText(QDir::toNativeSeparators(d));
}

void ExportOptionsDialog::onFormatChanged()
{
	const bool gif = format() == ClipExporter::Format::Gif;
	gifRow_->setVisible(gif);
	videoRow_->setVisible(!gif);
	exportBtn_->setText(ctx_.editDefaults ? QStringLiteral("Use these settings")
					     : QStringLiteral("Export %1").arg(formatName(format())));
	refresh();
}

bool ExportOptionsDialog::exportRange() const
{
	return !sparkMode() && scopeCombo_ && scopeCombo_->currentData().toInt() == 1;
}

double ExportOptionsDialog::exportSeconds() const
{
	if (sparkMode())
		return ctx_.sparkSeconds * sparkCount();
	if (batchMode())
		return batchSeconds();
	return exportRange() ? ctx_.rangeSeconds : ctx_.seconds;
}

// ---- Batch tab ----------------------------------------------------------------

namespace {
QString mmss(qint64 ms)
{
	const qint64 s = ms / 1000;
	return QStringLiteral("%1:%2.%3")
		.arg(s / 60)
		.arg(s % 60, 2, 10, QLatin1Char('0'))
		.arg((ms % 1000) / 100);
}
} // namespace

void ExportOptionsDialog::buildSeparateNames(QVBoxLayout *layout)
{
	separateTable_ = new QTableWidget(ctx_.separateClips.size(), 4, this);
	separateTable_->setObjectName(QStringLiteral("separateClipNames"));
	separateTable_->setHorizontalHeaderLabels({QStringLiteral("Clip"), QStringLiteral("Timeline range"),
		QStringLiteral("Duration"), QStringLiteral("File name (without extension)")});
	separateTable_->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
	separateTable_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Interactive);
	separateTable_->setColumnWidth(0, 140);
	separateTable_->horizontalHeader()->setSectionResizeMode(3, QHeaderView::Stretch);
	separateTable_->verticalHeader()->hide();
	separateTable_->setMinimumSize(580, 220);
	separateTable_->setWordWrap(false);
	for (int i = 0; i < ctx_.separateClips.size(); ++i) {
		const auto &clip = ctx_.separateClips[i];
		const QString range = QStringLiteral("%1 – %2 s").arg(clip.startMs / 1000.0, 0, 'f', 3)
			.arg((clip.startMs + clip.durationMs) / 1000.0, 0, 'f', 3);
		const QStringList values{clip.label, range, QStringLiteral("%1 s").arg(clip.durationMs / 1000.0, 0, 'f', 3), QString()};
		for (int col = 0; col < 4; ++col) {
			auto *item = new QTableWidgetItem(values[col]);
			item->setToolTip(values[col]);
			if (col != 3) item->setFlags(item->flags() & ~Qt::ItemIsEditable);
			separateTable_->setItem(i, col, item);
		}
	}
	layout->addWidget(separateTable_, 1);
	updateSeparateNames(true);
	auto *apply = new QPushButton(QStringLiteral("Apply shared name to all clips"), this);
	apply->setObjectName(QStringLiteral("applySeparateNames"));
	connect(apply, &QPushButton::clicked, this, [this]() { updateSeparateNames(true); refresh(); });
	auto *namesRow = new QHBoxLayout;
	namesRow->addWidget(apply, 1);
	namesRow->addWidget(questionHelp(QStringLiteral("Separate clip export help"), QStringLiteral(
		"<p>One file per selected video, image or text clip, using its full trimmed duration and linked audio. "
		"Other layers, background audio and separate voiceover are excluded. The project end marker does not limit these files.</p>"
		"<p>Quality settings on the left apply to every file. Files go into a new folder named after the shared clip name.</p>"), this));
	layout->addLayout(namesRow);
	separateError_ = new QLabel(this);
	separateError_->setObjectName(QStringLiteral("separateNamesError"));
	separateError_->setWordWrap(true);
	separateError_->setStyleSheet(QStringLiteral("color:#e5484d;"));
	layout->addWidget(separateError_);
	separateOpen_ = new QCheckBox(QStringLiteral("Open the folder when finished"), this);
	separateOpen_->setObjectName(QStringLiteral("separateOpenFolder"));
	separateOpen_->setChecked(true);
	layout->addWidget(separateOpen_);
}

void ExportOptionsDialog::updateSeparateNames(bool replaceAll)
{
	if (!separateTable_) return;
	const QSignalBlocker block(separateTable_);
	for (int i = 0; i < separateTable_->rowCount(); ++i) {
		auto *item = separateTable_->item(i, 3);
		if (replaceAll || !item->data(Qt::UserRole).toBool()) {
			item->setText(batch_export::clipName(nameEdit_->text(), i + 1, separateTable_->rowCount()));
			item->setData(Qt::UserRole, false);
		}
	}
}

QStringList ExportOptionsDialog::separateNames() const
{
	QStringList names;
	if (separateTable_)
		for (int i = 0; i < separateTable_->rowCount(); ++i)
			names.append(separateTable_->item(i, 3)->text());
	return names;
}

bool ExportOptionsDialog::separateOpenFolder() const
{
	return separateOpen_ && separateOpen_->isChecked();
}

QString ExportOptionsDialog::separateNameError() const
{
	if (!separate_clips::nameError({batch_export::safePrefix(fileName())}).isEmpty())
		return QStringLiteral("Choose a different shared clip name; this name is reserved for a system folder.");
	return separate_clips::nameError(separateNames());
}

void ExportOptionsDialog::accept()
{
	if (ctx_.editDefaults) {
		QDialog::accept();
		return;
	}
	if (batchMode() && hasVariations() && !ctx_.variantError.isEmpty()) {
		refresh();
		return;
	}
	if (!coverError().isEmpty()) {
		refresh();
		return;
	}
	// A count still waiting for the editing to pause: the export uses it.
	if (sparkRecountTimer_ && sparkRecountTimer_->isActive())
		recountSparkNow();
	if (separateTable_ && !separateNameError().isEmpty()) {
		refresh();
		separateTable_->setFocus();
		return;
	}
	QDialog::accept();
}

void ExportOptionsDialog::buildBatchTab()
{
	auto *page = new QWidget(this);
	auto *v = new QVBoxLayout(page);
	// One tab, two lists: Multi-Cut's cuts, or Full editing's versions (its
	// Random texts and Random clips).
	const bool variants = hasVariations();
	const auto population = variation_sampling::count(variationSizes());
	if (variants) {
		if (!ctx_.variantError.isEmpty()) {
			auto *error = new QLabel(ctx_.variantError, page);
			error->setObjectName(QStringLiteral("variationInstanceError"));
			error->setWordWrap(true);
			error->setStyleSheet(QStringLiteral("color:#f2a0a0;"));
			v->addWidget(error);
		}
		auto *selection = new QHBoxLayout;
		variationMode_ = new QComboBox(page);
		variationMode_->setObjectName(QStringLiteral("variationSelectionMode"));
		if (population.value <= variation_sampling::kListLimit) {
			variationMode_->addItem(QStringLiteral("Choose variations"), false);
		}
		variationMode_->addItem(QStringLiteral("Random selection"), true);
		variationCount_ = new QSpinBox(page);
		variationCount_->setObjectName(QStringLiteral("variationRandomCount"));
		variationCount_->setRange(
			1,
			int(std::max<qint64>(1, std::min<qint64>(population.value, variation_sampling::kListLimit))));
		variationCount_->setValue(std::min(10, variationCount_->maximum()));
		variationCount_->setSuffix(QStringLiteral(" variations"));
		variationCount_->setKeyboardTracking(false);
		variationAgain_ = new QPushButton(QStringLiteral("Pick again"), page);
		variationAgain_->setObjectName(QStringLiteral("variationPickAgain"));
		variationAgain_->setToolTip(
			QStringLiteral("Draw a fresh sample from all combinations. Nothing is rendered until Export."));
		selection->addWidget(variationMode_, 1);
		selection->addWidget(variationCount_);
		selection->addWidget(variationAgain_);
		v->addLayout(selection);
	}

	batchList_ = new QListWidget(page);
	batchList_->setSelectionMode(QAbstractItemView::NoSelection);
	const int n = ctx_.batchCuts.size();
	if (variants) {
		rebuildVariationList();
	}
	for (int i = 0; i < n && !variants; ++i) {
		const Context::BatchCut &c = ctx_.batchCuts[i];
		const double sp = c.speed > 0.01 ? c.speed : 1.0;
		const double outSec = (c.endMs - c.startMs) / 1000.0 / sp;
		QString text = QStringLiteral("%1    %2 – %3    %4 s")
				       .arg(i + 1, 2, 10, QLatin1Char('0'))
				       .arg(mmss(c.startMs), mmss(c.endMs))
				       .arg(outSec, 0, 'f', 1);
		if (std::abs(sp - 1.0) > 0.001)
			text += QStringLiteral("   (%1×)").arg(sp, 0, 'g', 3);
		auto *item = new QListWidgetItem(text, batchList_);
		item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
		item->setCheckState(Qt::Checked);
	}
	v->addWidget(batchList_, 1);

	auto *row = new QHBoxLayout;
	auto *all = new QPushButton(QStringLiteral("All"), page);
	auto *none = new QPushButton(QStringLiteral("None"), page);
	connect(all, &QPushButton::clicked, this, [this]() {
		{
			const QSignalBlocker block(batchList_);
			for (int i = 0; i < batchList_->count(); ++i) {
				batchList_->item(i)->setCheckState(Qt::Checked);
			}
		}
		refresh();
	});
	connect(none, &QPushButton::clicked, this, [this]() {
		{
			const QSignalBlocker block(batchList_);
			for (int i = 0; i < batchList_->count(); ++i) {
				batchList_->item(i)->setCheckState(Qt::Unchecked);
			}
		}
		refresh();
	});
	if (variants) {
		all->setText(QStringLiteral("All shown"));
	}
	row->addWidget(all);
	row->addWidget(none);
	batchCount_ = new QLabel(page);
	row->addWidget(batchCount_, 1);
	row->addWidget(questionHelp(variants ? QStringLiteral("Variation export help") : QStringLiteral("Cut export help"),
		variants
			? QStringLiteral(
				  "<p>Every version is the whole video with only the Random texts and Random clips changed. "
				  "Each combination gets its own file in a new folder under the folder chosen on Single video, "
				  "using that tab's format, quality, size and audio.</p>"
				  "<p>Choose Random selection to export the number you pick without repeating a combination. "
				  "Linked Random Clip copies use different source moments within each video. Repeated video/start "
				  "choices count once, using the first choice's XY.</p>")
			: QStringLiteral(
				  "<p>Each cut becomes its own file in a new folder under the folder chosen on Single video. "
				  "It uses that tab's format, quality, size, crop and audio. Each cut keeps its own speed.</p>"),
		page));
	v->addLayout(row);

	auto *form = new QFormLayout;
	batchPrefix_ = new QLineEdit(ctx_.defaultName, page);
	batchPrefix_->setObjectName(QStringLiteral("batchPrefix"));
	batchPrefix_->setToolTip(variants ? QStringLiteral("Files are named Prefix_01_the-text, Prefix_02_… and "
							   "the folder is named after the prefix too.")
					  : QStringLiteral("Files are named Prefix_01, Prefix_02… and the folder is "
							   "named after the prefix too."));
	form->addRow(QStringLiteral("Name prefix"), batchPrefix_);
	batchOpen_ = new QCheckBox(QStringLiteral("Open the folder when done"), page);
	batchOpen_->setObjectName(QStringLiteral("batchOpenFolder"));
	batchOpen_->setChecked(true);
	form->addRow(QString(), batchOpen_);
	v->addLayout(form);
	if (variants) {
		buildCoverOptions(v, variationCover_, QStringLiteral("variationCover"));
		connect(variationMode_, &QComboBox::currentIndexChanged, this, [this]() { rebuildVariationList(); });
		connect(variationCount_, &QSpinBox::valueChanged, this, [this]() { rebuildVariationList(); });
		connect(variationAgain_, &QPushButton::clicked, this, &ExportOptionsDialog::rebuildVariationList);
	}

	batchTabIndex_ = tabs_->addTab(
		page, variants ? (population.value <= variation_sampling::kListLimit
					  ? QStringLiteral("Variations  (%1 versions)").arg(population.value)
					  : QStringLiteral("Variations"))
			       : QStringLiteral("Batch  (%1 cuts)").arg(n));
}

bool ExportOptionsDialog::hasVariations() const
{
	return !ctx_.variantLabels.isEmpty() || !ctx_.variantOptionCounts.isEmpty();
}

QVector<int> ExportOptionsDialog::variationSizes() const
{
	return !ctx_.variantOptionCounts.isEmpty() ? ctx_.variantOptionCounts
	       : ctx_.variantLabels.isEmpty()      ? QVector<int>()
						   : QVector<int>{int(ctx_.variantLabels.size())};
}

void ExportOptionsDialog::rebuildVariationList()
{
	if (!variationMode_ || !batchList_) {
		return;
	}
	const bool random = variationMode_->currentData().toBool();
	variationCount_->setEnabled(random);
	variationAgain_->setEnabled(random);
	const QVector<int> sizes = variationSizes();
	const auto population = variation_sampling::count(sizes);
	QVector<QVector<int>> picks;
	if (!ctx_.variantError.isEmpty()) {
		// Keep the tab visible so the user can see what needs fixing.
	} else if (random) {
		picks = variation_sampling::sample(sizes, variationCount_->value());
	} else {
		for (qint64 i = 0; i < std::min<qint64>(population.value, variation_sampling::kListLimit); ++i) {
			picks.append(variation_sampling::at(sizes, i));
		}
	}
	{
		const QSignalBlocker block(batchList_);
		batchList_->clear();
		displayedVariations_.clear();
		for (const QVector<int> &pick : picks) {
			const qint64 number = population.overflow ? qint64(displayedVariations_.size()) + 1
								  : variation_sampling::indexOf(sizes, pick) + 1;
			const QString label = ctx_.variantLabel ? ctx_.variantLabel(pick)
								: ctx_.variantLabels.value(int(number - 1));
			displayedVariations_.append({pick, number});
			auto *item = new QListWidgetItem(
				QStringLiteral("%1    %2").arg(number, 2, 10, QLatin1Char('0')).arg(label), batchList_);
			item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
			item->setCheckState(Qt::Checked);
			item->setToolTip(label);
		}
	}
	if (exportBtn_) {
		refresh();
	}
}

void ExportOptionsDialog::buildCoverOptions(QVBoxLayout *layout, CoverControls &c, const QString &key)
{
	c.key = key;
	c.box = new QGroupBox(QStringLiteral("Numbered cover thumbnail"), layout->parentWidget());
	c.box->setObjectName(key + QStringLiteral("Enabled"));
	c.box->setCheckable(true);
	c.box->setChecked(false);
	auto *outer = new QVBoxLayout(c.box);
	c.details = new QWidget(c.box);
	auto *row = new QHBoxLayout(c.details);
	row->setContentsMargins(0, 0, 0, 0);
	auto *form = new QFormLayout;
	c.prefix = new QLineEdit(c.details);
	c.prefix->setObjectName(key + QStringLiteral("Prefix"));
	c.prefix->setMaxLength(80);
	c.prefix->setPlaceholderText(QStringLiteral("Optional, e.g. Day "));
	c.suffix = new QLineEdit(c.details);
	c.suffix->setObjectName(key + QStringLiteral("Suffix"));
	c.suffix->setMaxLength(80);
	c.suffix->setPlaceholderText(QStringLiteral("Optional, e.g.  — Devlog"));
	form->addRow(QStringLiteral("Prefix"), c.prefix);
	form->addRow(QStringLiteral("Suffix"), c.suffix);
	c.number = new QCheckBox(QStringLiteral("Include number"), c.details);
	c.number->setObjectName(key + QStringLiteral("Number"));
	c.number->setChecked(true);
	form->addRow(c.number);
	auto *numbers = new QHBoxLayout;
	c.start = new QSpinBox(c.details);
	c.start->setObjectName(key + QStringLiteral("Start"));
	c.start->setRange(0, 999999);
	c.start->setValue(1);
	c.start->setPrefix(QStringLiteral("Start: "));
	c.start->setToolTip(QStringLiteral(
		"The first version's number. Variations keep their list numbers when only some versions are selected."));
	c.digits = new QSpinBox(c.details);
	c.digits->setObjectName(key + QStringLiteral("Digits"));
	c.digits->setRange(1, 6);
	c.digits->setSuffix(QStringLiteral(" digits"));
	c.digits->setToolTip(QStringLiteral("Minimum number of digits: 3 shows 001, 002, 003…"));
	numbers->addWidget(c.start);
	numbers->addWidget(c.digits);
	form->addRow(numbers);
	c.firstFrame = new QCheckBox(QStringLiteral("Also use as first video frame"), c.details);
	c.firstFrame->setObjectName(key + QStringLiteral("FirstFrame"));
	c.firstFrame->setToolTip(QStringLiteral(
		"For galleries that ignore embedded covers. Replaces only the first frame; no extra card, duration or audio change."));
	auto *firstFrameRow = new QHBoxLayout;
	firstFrameRow->addWidget(c.firstFrame);
	firstFrameRow->addWidget(questionHelp(QStringLiteral("Numbered cover help"), QStringLiteral(
		"<p>Windows and iPhone galleries may choose their own video frame. Enable the first-frame option "
		"to use the cover as the first frame as well as the thumbnail.</p>"), c.details));
	firstFrameRow->addStretch(1);
	form->addRow(firstFrameRow);
	row->addLayout(form, 1);
	c.preview = new QLabel(c.details);
	c.preview->setObjectName(key + QStringLiteral("Preview"));
	c.preview->setFixedSize(176, 112);
	c.preview->setAlignment(Qt::AlignCenter);
	c.preview->setStyleSheet(QStringLiteral("background:#151619; border:1px solid #464a52;"));
	c.preview->setToolTip(QStringLiteral(
		"Preview over the current editor frame. Each exported cover uses a frame from that version's own finished video."));
	row->addWidget(c.preview);
	outer->addWidget(c.details);
	c.warning = new QLabel(c.box);
	c.warning->setWordWrap(true);
	outer->addWidget(c.warning);
	layout->addWidget(c.box);
	connect(c.box, &QGroupBox::toggled, this, &ExportOptionsDialog::refresh);
	for (auto *edit : {c.prefix, c.suffix}) {
		connect(edit, &QLineEdit::textChanged, this, &ExportOptionsDialog::refresh);
	}
	for (auto *spin : {c.start, c.digits}) {
		connect(spin, &QSpinBox::valueChanged, this, &ExportOptionsDialog::refresh);
	}
	connect(c.number, &QCheckBox::toggled, this, &ExportOptionsDialog::refresh);
	connect(c.firstFrame, &QCheckBox::toggled, this, &ExportOptionsDialog::refresh);
}

cover::Numbering ExportOptionsDialog::readCoverOptions(const CoverControls &c) const
{
	cover::Numbering out;
	if (!c.box) {
		return out;
	}
	out.enabled = c.box->isChecked();
	out.includeNumber = c.number->isChecked();
	out.prefix = c.prefix->text();
	out.suffix = c.suffix->text();
	out.start = c.start->value();
	out.digits = c.digits->value();
	out.firstFrame = c.firstFrame->isChecked();
	return out;
}

cover::Numbering ExportOptionsDialog::numberedCover() const
{
	if (sparkMode()) {
		return readCoverOptions(sparkCover_);
	}
	if (batchMode() && hasVariations()) {
		return readCoverOptions(variationCover_);
	}
	return {};
}

QString ExportOptionsDialog::coverError() const
{
	const auto settings = numberedCover();
	if (!settings.enabled) {
		return {};
	}
	if (format() != ClipExporter::Format::Mp4) {
		return QStringLiteral("Choose MP4, or turn off numbered covers.");
	}
	if (settings.textFor(1).trimmed().isEmpty()) {
		return QStringLiteral("Enter a prefix/suffix or enable numbering.");
	}
	return {};
}

void ExportOptionsDialog::refreshCoverOptions(CoverControls &c)
{
	if (!c.box) {
		return;
	}
	const bool supported = format() == ClipExporter::Format::Mp4;
	c.details->setVisible(c.box->isChecked());
	c.details->setEnabled(supported);
	c.start->setEnabled(c.number->isChecked());
	c.digits->setEnabled(c.number->isChecked());
	const auto settings = readCoverOptions(c);
	const QString label = settings.textFor(1);
	const QString warning =
		!supported
			? QStringLiteral(
				  "Numbered covers require MP4. Choose it on the Single video tab, or turn this option off.")
		: settings.enabled && label.trimmed().isEmpty()
			? QStringLiteral("Enter text or enable numbering.")
			: QString();
	c.warning->setText(warning);
	c.warning->setVisible(c.box->isChecked() && !warning.isEmpty());
	QSize size = outputSize().isEmpty() ? ctx_.sourceSize : outputSize();
	if (size.isEmpty()) {
		size = QSize(320, 180);
	}
	size.scale(176, 112, Qt::KeepAspectRatio);
	QImage image;
	if (!ctx_.previewFrame.isNull()) {
		image = ctx_.previewFrame.scaled(size, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
	} else {
		image = QImage(size, QImage::Format_RGB32);
		image.fill(QColor(40, 44, 50));
	}
	cover::drawLabel(image, label);
	c.preview->setPixmap(QPixmap::fromImage(image));
	c.preview->setAccessibleName(QStringLiteral("Cover preview: %1").arg(label));
}

void ExportOptionsDialog::buildSparkTab()
{
	auto *page = new QWidget(this);
	auto *layout = new QVBoxLayout(page);
	auto *form = new QFormLayout;
	sparkRequested_ = new QSpinBox(page);
	sparkRequested_->setObjectName(QStringLiteral("sparkRequested"));
	sparkRequested_->setRange(1, spark::kMaxExports);
	sparkRequested_->setValue(10);
	auto *requestRow = new QHBoxLayout;
	requestRow->addWidget(sparkRequested_, 1);
	requestRow->addWidget(questionHelp(QStringLiteral("Spark export help"), QStringLiteral(
		"<p>Spark shuffles all the footage into unique orders, including clips after the end marker. Each video "
		"stops at the end marker, or runs the full length when there is no marker.</p>"
		"<p>Set how many starred favorites to use and where they go. Each video includes the favorites it picks "
		"and any clips marked Must include. Opening clips start the video and take turns when there are several. "
		"Mark clips under Organize in the clip menu. Groups and linked media stay together.</p>"
		"<p>Each Random Clip independently picks one option per video and keeps its source time and framing. These choices "
		"increase the number of unique videos. Each Random Text picks one option per video. Text choices leave "
		"the video count unchanged. Background sound and separate text keep their times.</p>"
		"<p>The editor stays unchanged. Format, quality, size, frame rate, folder and audio come from Single video.</p>"), page));
	form->addRow(QStringLiteral("Videos requested"), requestRow);

	// How the favorites are used: how many in each video, and where.
	const TlSparkSettings &st = ctx_.sparkSettings;
	const int pool = ctx_.sparkFavorites;
	auto *range = new QWidget(page);
	auto *rangeRow = new QHBoxLayout(range);
	rangeRow->setContentsMargins(0, 0, 0, 0);
	sparkFavAll_ = new QCheckBox(QStringLiteral("All of them"), range);
	sparkFavAll_->setObjectName(QStringLiteral("sparkFavAll"));
	sparkFavAll_->setChecked(st.favoritesMin < 0);
	sparkFavMin_ = new QSpinBox(range);
	sparkFavMin_->setObjectName(QStringLiteral("sparkFavMin"));
	sparkFavMin_->setRange(0, pool);
	sparkFavMax_ = new QSpinBox(range);
	sparkFavMax_->setObjectName(QStringLiteral("sparkFavMax"));
	sparkFavMax_->setRange(0, pool);
	if (st.favoritesMin < 0) {
		// A starting point for when "All of them" is switched off.
		sparkFavMin_->setValue(std::min(1, pool));
		sparkFavMax_->setValue(std::min(3, pool));
	} else {
		sparkFavMin_->setValue(st.favoritesMin);
		sparkFavMax_->setValue(st.favoritesMax < 0 ? pool : std::max(st.favoritesMax, st.favoritesMin));
	}
	rangeRow->addWidget(sparkFavAll_);
	rangeRow->addWidget(new QLabel(QStringLiteral("or from"), range));
	rangeRow->addWidget(sparkFavMin_);
	rangeRow->addWidget(new QLabel(QStringLiteral("to"), range));
	rangeRow->addWidget(sparkFavMax_);
	rangeRow->addStretch();
	range->setEnabled(pool > 0);
	range->setToolTip(QStringLiteral("Each video picks a random number of favorites in this range; the "
					 "ones it does not pick are left out of it."));
	form->addRow(QStringLiteral("Favorites per video"), range);
	sparkPlacement_ = new QComboBox(page);
	sparkPlacement_->setObjectName(QStringLiteral("sparkPlacement"));
	sparkPlacement_->addItem(QStringLiteral("Always first"), int(TlSparkSettings::Placement::First));
	sparkPlacement_->addItem(QStringLiteral("Spread out"), int(TlSparkSettings::Placement::Spread));
	sparkPlacement_->addItem(QStringLiteral("At the beginning and the end"), int(TlSparkSettings::Placement::Ends));
	sparkPlacement_->addItem(QStringLiteral("Anywhere (random)"), int(TlSparkSettings::Placement::Random));
	sparkPlacement_->setCurrentIndex(std::max(0, sparkPlacement_->findData(int(st.placement))));
	sparkPlacement_->setEnabled(pool > 0);
	sparkPlacement_->setToolTip(QStringLiteral(
		"Spread out: evenly through the part that is seen, starting with one. Beginning and end: half "
		"of them open the video (after any opening clip), the rest finish it before the end marker. "
		"Anywhere: shuffled in with the other clips, at random places in each video."));
	form->addRow(QStringLiteral("Favorites go"), sparkPlacement_);

	sparkPrefix_ = new QLineEdit(ctx_.defaultName + QStringLiteral("_spark"), page);
	sparkPrefix_->setObjectName(QStringLiteral("sparkPrefix"));
	form->addRow(QStringLiteral("File prefix"), sparkPrefix_);
	sparkOpen_ = new QCheckBox(QStringLiteral("Open the folder when finished"), page);
	sparkOpen_->setChecked(true);
	sparkOpen_->setObjectName(QStringLiteral("sparkOpenFolder"));
	form->addRow(QString(), sparkOpen_);
	layout->addLayout(form);
	buildCoverOptions(layout, sparkCover_, QStringLiteral("sparkCover"));
	sparkStats_ = new QLabel(page);
	sparkStats_->setObjectName(QStringLiteral("sparkStats"));
	sparkStats_->setWordWrap(true);
	layout->addWidget(sparkStats_);
	updateSparkStats();
	sparkCount_ = new QLabel(page);
	sparkCount_->setObjectName(QStringLiteral("sparkActualCount"));
	sparkCount_->setWordWrap(true);
	layout->addWidget(sparkCount_);
	if (!ctx_.sparkError.isEmpty()) {
		auto *error = new QLabel(ctx_.sparkError, page);
		error->setWordWrap(true);
		layout->addWidget(error);
	}
	layout->addStretch();
	auto *scroll = new QScrollArea(tabs_);
	scroll->setFrameShape(QFrame::NoFrame);
	scroll->setWidgetResizable(true);
	scroll->setWidget(page);
	sparkTabIndex_ = tabs_->addTab(scroll, QStringLiteral("Spark"));
	connect(sparkRequested_, &QSpinBox::valueChanged, this, &ExportOptionsDialog::refresh);

	// Counting can take a moment on a big timeline: it waits for a pause in
	// the editing rather than running on every click of a spin box.
	sparkRecountTimer_ = new QTimer(this);
	sparkRecountTimer_->setSingleShot(true);
	sparkRecountTimer_->setInterval(250);
	connect(sparkRecountTimer_, &QTimer::timeout, this, &ExportOptionsDialog::recountSparkNow);
	connect(sparkFavAll_, &QCheckBox::toggled, this, &ExportOptionsDialog::sparkSettingsEdited);
	connect(sparkFavMin_, &QSpinBox::valueChanged, this, [this](int v) {
		if (sparkFavMax_->value() < v)
			sparkFavMax_->setValue(v);
		sparkSettingsEdited();
	});
	connect(sparkFavMax_, &QSpinBox::valueChanged, this, [this](int v) {
		if (sparkFavMin_->value() > v)
			sparkFavMin_->setValue(v);
		sparkSettingsEdited();
	});
	connect(sparkPlacement_, &QComboBox::currentIndexChanged, this, &ExportOptionsDialog::sparkSettingsEdited);
	sparkFavMin_->setEnabled(!sparkFavAll_->isChecked());
	sparkFavMax_->setEnabled(!sparkFavAll_->isChecked());
}

TlSparkSettings ExportOptionsDialog::sparkSettings() const
{
	TlSparkSettings s = ctx_.sparkSettings;
	if (!sparkFavAll_)
		return s;
	const bool all = sparkFavAll_->isChecked();
	s.favoritesMin = all ? -1 : sparkFavMin_->value();
	s.favoritesMax = all ? -1 : sparkFavMax_->value();
	s.placement = TlSparkSettings::Placement(sparkPlacement_->currentData().toInt());
	return s;
}

void ExportOptionsDialog::sparkSettingsEdited()
{
	sparkFavMin_->setEnabled(!sparkFavAll_->isChecked());
	sparkFavMax_->setEnabled(!sparkFavAll_->isChecked());
	if (ctx_.sparkRecount && ctx_.sparkError.isEmpty())
		sparkRecountTimer_->start();
}

void ExportOptionsDialog::recountSparkNow()
{
	if (sparkRecountTimer_)
		sparkRecountTimer_->stop();
	if (!ctx_.sparkRecount || !ctx_.sparkError.isEmpty())
		return;
	const Context::SparkCount c = ctx_.sparkRecount(sparkSettings());
	ctx_.sparkUniqueOrders = c.uniqueOrders;
	ctx_.sparkUniqueOrdersAtLeast = c.atLeast;
	updateSparkStats();
	refresh();
}

void ExportOptionsDialog::updateSparkStats()
{
	if (!sparkStats_)
		return;
	const QString unique = ctx_.sparkUniqueOrders >= spark::kOrderCountCap
		? QStringLiteral("more than 1,000,000,000")
		: ctx_.sparkUniqueOrdersAtLeast ? QStringLiteral("at least %1").arg(ctx_.sparkUniqueOrders)
						: QString::number(ctx_.sparkUniqueOrders);
	QString favorites = QStringLiteral("%1 favorites").arg(ctx_.sparkFavorites);
	if (ctx_.sparkMusts)
		favorites += QStringLiteral(" (%1 must include)").arg(ctx_.sparkMusts);
	QString text = QStringLiteral("%1 footage blocks · %2").arg(ctx_.sparkBlocks).arg(favorites);
	if (ctx_.sparkOpeners)
		text += ctx_.sparkOpeners == 1 ? QStringLiteral(" · 1 opening clip")
					       : QStringLiteral(" · %1 opening clips").arg(ctx_.sparkOpeners);
	sparkStats_->setText(text + QStringLiteral(" · %1 unique videos").arg(unique));
}

bool ExportOptionsDialog::sparkMode() const
{
	return tabs_ && sparkTabIndex_ >= 0 && tabs_->currentIndex() == sparkTabIndex_;
}

int ExportOptionsDialog::sparkCount() const
{
	if (!sparkRequested_ || !ctx_.sparkError.isEmpty())
		return 0;
	// A lower bound is not a limit: there may well be enough.
	return ctx_.sparkUniqueOrdersAtLeast ? sparkRequested_->value()
					     : int(std::min<qint64>(sparkRequested_->value(), ctx_.sparkUniqueOrders));
}

QString ExportOptionsDialog::sparkPrefix() const
{
	return sparkPrefix_ ? sparkPrefix_->text() : QString();
}

bool ExportOptionsDialog::sparkOpenFolder() const
{
	return sparkOpen_ && sparkOpen_->isChecked();
}

void ExportOptionsDialog::setSparkTabForTest(bool on)
{
	if (tabs_ && sparkTabIndex_ >= 0) tabs_->setCurrentIndex(on ? sparkTabIndex_ : 0);
}

bool ExportOptionsDialog::batchMode() const
{
	return tabs_ && batchTabIndex_ >= 0 && tabs_->currentIndex() == batchTabIndex_;
}

void ExportOptionsDialog::setBatchTabForTest(bool on)
{
	if (tabs_ && batchTabIndex_ >= 0)
		tabs_->setCurrentIndex(on ? batchTabIndex_ : 0);
}

QVector<int> ExportOptionsDialog::batchSelection() const
{
	QVector<int> out;
	if (!batchList_)
		return out;
	for (int i = 0; i < batchList_->count(); ++i)
		if (batchList_->item(i)->checkState() == Qt::Checked)
			out.push_back(i);
	return out;
}

QVector<ExportOptionsDialog::Variation> ExportOptionsDialog::variationSelection() const
{
	QVector<Variation> out;
	for (int row : batchSelection()) {
		if (row >= 0 && row < displayedVariations_.size()) {
			out.append(displayedVariations_[row]);
		}
	}
	return out;
}

QString ExportOptionsDialog::batchPrefix() const
{
	return batchPrefix_ ? batchPrefix_->text() : QString();
}

bool ExportOptionsDialog::batchOpenFolder() const
{
	return batchOpen_ && batchOpen_->isChecked();
}

double ExportOptionsDialog::batchSeconds() const
{
	double total = 0.0;
	if (hasVariations()) {
		return ctx_.seconds * batchSelection().size(); // every version is the whole video
	}
	for (int i : batchSelection()) {
		const Context::BatchCut &c = ctx_.batchCuts[i];
		const double sp = c.speed > 0.01 ? c.speed : 1.0;
		total += (c.endMs - c.startMs) / 1000.0 / sp;
	}
	return total;
}

void ExportOptionsDialog::onScopeChanged()
{
	// Follow the name along with the scope, but only while it is still one of
	// the two suggestions: the moment someone types their own, it is theirs.
	if (nameEdit_ && !ctx_.rangeName.isEmpty()) {
		const QString cur = nameEdit_->text().trimmed();
		if (cur == ctx_.defaultName || cur == ctx_.rangeName || cur.isEmpty())
			nameEdit_->setText(exportRange() ? ctx_.rangeName : ctx_.defaultName);
	}
	refresh();
}

double ExportOptionsDialog::frameRate() const
{
	return fpsCombo_ ? fpsCombo_->currentData().toDouble() : 0.0;
}

double ExportOptionsDialog::effectiveFps() const
{
	if (format() == ClipExporter::Format::Gif)
		return double(gifFpsSpin_->value());
	return frameRate() > 0.0 ? frameRate() : ctx_.fps;
}

QSize ExportOptionsDialog::outputSize() const
{
	const int data = resCombo_->currentData().toInt();
	if (data == 0)
		return QSize(); // original
	if (data > 0) {
		if (!ctx_.sourceSize.isValid())
			return QSize();
		const int w = int(std::lround(double(ctx_.sourceSize.width()) * data /
					      ctx_.sourceSize.height())) &
			      ~1;
		return QSize(std::max(2, w), data & ~1);
	}
	return QSize(customW_->value() & ~1, customH_->value() & ~1);
}

void ExportOptionsDialog::refresh()
{
	refreshCoverOptions(variationCover_);
	refreshCoverOptions(sparkCover_);
	customRow_->setVisible(resCombo_->currentData().toInt() < 0);
	if (tabs_) {
		const int sel = batchSelection().size();
		const bool variants = hasVariations();
		const auto population = variation_sampling::count(variationSizes());
		const QString total = variants ? (population.overflow
							  ? QStringLiteral("at least %1").arg(population.value)
							  : QString::number(population.value))
					       : QString::number(ctx_.batchCuts.size());
		if (batchCount_)
			batchCount_->setText(QStringLiteral("%1 of %2 selected · %3 s in all")
						     .arg(sel)
						     .arg(total)
						     .arg(batchSeconds(), 0, 'f', 1));
		if (batchMode()) {
			const QString unit = variants ? QStringLiteral("video") : QStringLiteral("clip");
			exportBtn_->setText(sel == 1 ? QStringLiteral("Export 1 %1").arg(unit)
						     : QStringLiteral("Export %1 %2s").arg(sel).arg(unit));
			exportBtn_->setEnabled(sel > 0 && (!variants || ctx_.variantError.isEmpty()));
		} else {
			exportBtn_->setText(QStringLiteral("Export"));
			exportBtn_->setEnabled(true);
		}
	}

	if (sparkCount_) {
		QString count = QStringLiteral("%1 videos will export.").arg(sparkCount());
		if (sparkRequested_->value() > ctx_.sparkUniqueOrders && !ctx_.sparkUniqueOrdersAtLeast &&
		    ctx_.sparkError.isEmpty())
			count += QStringLiteral(
				" Fewer unique videos exist than requested; equivalent footage and choices count as the same video.");
		sparkCount_->setText(count);
	}
	if (sparkMode()) {
		exportBtn_->setText(QStringLiteral("Export %1 Spark videos").arg(sparkCount()));
		exportBtn_->setEnabled(sparkCount() > 0);
	}
	if (separateTable_) {
		const QString error = separateNameError();
		separateError_->setText(error);
		separateError_->setVisible(!error.isEmpty());
		exportBtn_->setText(QStringLiteral("Export %1 clips").arg(separateTable_->rowCount()));
		exportBtn_->setEnabled(error.isEmpty());
	}
	const QSize out = outputSize().isValid() ? outputSize() : ctx_.sourceSize;
	if (qualityLabel_)
		qualityLabel_->setText(
			QStringLiteral("%1 · CRF %2").arg(qualityWord(videoCrf())).arg(videoCrf()));
	// 4:4:4 is an H.264 thing here; VP9 in this build is 4:2:0 only, so the box
	// is disabled rather than silently ignored.
	if (chroma444Check_)
		chroma444Check_->setEnabled(format() != ClipExporter::Format::WebM);

	const bool gif = format() == ClipExporter::Format::Gif;
	const bool audio = !gif && keepAudio() && ctx_.canKeepAudio &&
			   format() != ClipExporter::Format::WebM;
	QString text =
		QStringLiteral("Format:      %1\nResolution:  %2\nFrame rate:  %3 fps\n"
			       "Duration:    %4 s\nAudio:       %5")
			.arg(formatName(format()))
			.arg(out.isValid() ? QStringLiteral("%1×%2").arg(out.width()).arg(out.height())
					   : QStringLiteral("—"))
			.arg(effectiveFps(), 0, 'g', 4)
			.arg(exportSeconds(), 0, 'f', 1)
			.arg(audio ? QStringLiteral("Yes") : QStringLiteral("No"));
	// Spelled out when it is NOT the whole project, so a short duration reads as
	// a deliberate excerpt rather than as something having gone wrong.
	if (exportRange())
		text += QStringLiteral("\nScope:       Selection only");
	const auto cover = numberedCover();
	if (cover.enabled) {
		text += QStringLiteral("\nCover:       %1%2")
				.arg(cover.textFor(1),
				     cover.firstFrame ? QStringLiteral(" (also first frame)") : QString());
	}
	const QString coverWhy = coverError();
	if (!coverWhy.isEmpty()) {
		exportBtn_->setEnabled(false);
		text += QLatin1Char('\n') + coverWhy;
	}
	summary_->setText(text);

	sizeValue_->setText(QStringLiteral("≈ %1").arg(humanFileSize(estimatedBytes())));
}

qint64 ExportOptionsDialog::estimatedBytes() const
{
	const QSize out = outputSize().isValid() ? outputSize() : ctx_.sourceSize;
	ExportEstimateInput in;
	in.format = format();
	in.width = out.width();
	in.height = out.height();
	in.fps = effectiveFps();
	in.seconds = exportSeconds();
	in.videoCrf = videoCrf();
	in.chroma444 = chroma444();
	in.keepAudio = keepAudio() && ctx_.canKeepAudio;
	in.gifColors = gifColors();
	in.gifDither = gifDither();
	return estimateExportBytes(in);
}

QJsonObject ExportOptionsDialog::rememberedSettings()
{
	QSettings s;
	s.beginGroup(QLatin1String(kGroup));
	QJsonObject values;
	for (const QString &key : s.allKeys())
		values.insert(key, QJsonValue::fromVariant(s.value(key)));
	return values;
}

void ExportOptionsDialog::loadRemembered()
{
	const QJsonObject settings = ctx_.exportSettings ? *ctx_.exportSettings : rememberedSettings();
	const auto value = [&settings](const QString &key, const QVariant &fallback = QVariant()) {
		const auto found = settings.constFind(key);
		return found != settings.constEnd() ? found.value().toVariant() : fallback;
	};
	for (CoverControls *c : {&variationCover_, &sparkCover_}) {
		if (!c->box) {
			continue;
		}
		const QString key = c->key + QLatin1Char('/');
		c->prefix->setText(value(key + QStringLiteral("prefix")).toString());
		c->suffix->setText(value(key + QStringLiteral("suffix")).toString());
		c->start->setValue(value(key + QStringLiteral("start"), 1).toInt());
		c->digits->setValue(value(key + QStringLiteral("digits"), 1).toInt());
		c->number->setChecked(value(key + QStringLiteral("number"), true).toBool());
		c->firstFrame->setChecked(value(key + QStringLiteral("firstFrame"), false).toBool());
		c->box->setChecked(value(key + QStringLiteral("enabled"), false).toBool());
	}
	const QString fld = value(QStringLiteral("folder")).toString();
	if (!fld.isEmpty() && QDir(fld).exists())
		folderEdit_->setText(QDir::toNativeSeparators(fld));

	if (batchOpen_)
		batchOpen_->setChecked(value(QStringLiteral("batchOpenFolder"), true).toBool());
	const int fmt = value(QStringLiteral("format"), -1).toInt();
	const int fi = formatCombo_->findData(fmt);
	if (fi >= 0)
		formatCombo_->setCurrentIndex(fi);

	// The resolution is remembered as a HEIGHT rather than an index: the preset
	// list depends on the source, so index 2 means 480p for one clip and
	// nothing at all for the next.
	const int rh = value(QStringLiteral("resHeight"), 0).toInt();
	const int ri = resCombo_->findData(rh);
	if (ri >= 0)
		resCombo_->setCurrentIndex(ri);
	if ((ctx_.exportSettings || ctx_.editDefaults) && rh == -1) {
		customW_->setValue(value(QStringLiteral("customW"), customW_->value()).toInt());
		customH_->setValue(value(QStringLiteral("customH"), customH_->value()).toInt());
	}

	// Remember the explicit output rate by value, including one above the new
	// project's original rate. Unknown values keep the default Original choice.
	const double fps = value(QStringLiteral("fps"), 0.0).toDouble();
	for (int i = 0; i < fpsCombo_->count(); ++i)
		if (std::abs(fpsCombo_->itemData(i).toDouble() - fps) < 0.001) {
			fpsCombo_->setCurrentIndex(i);
			break;
		}

	qualitySlider_->setValue(sliderForCrf(value(QStringLiteral("crf"), kDefaultCrf).toInt()));
	gifFpsSpin_->setValue(value(QStringLiteral("gifFps"), 15).toInt());
	const int gc = gifColorsCombo_->findData(value(QStringLiteral("gifColors"), 256).toInt());
	if (gc >= 0)
		gifColorsCombo_->setCurrentIndex(gc);
	gifDitherCheck_->setChecked(value(QStringLiteral("gifDither"), true).toBool());
	gifLoopCheck_->setChecked(value(QStringLiteral("gifLoop"), true).toBool());
	const int ei = effortCombo_->findData(
		value(QStringLiteral("effort"), int(kDefaultEffort)).toInt());
	if (ei >= 0)
		effortCombo_->setCurrentIndex(ei);
	chroma444Check_->setChecked(value(QStringLiteral("chroma444"), kDefaultChroma444).toBool());
	if (ctx_.canKeepAudio)
		audioCheck_->setChecked(value(QStringLiteral("keepAudio"), true).toBool());
}

QJsonObject ExportOptionsDialog::settingsForNextExport() const
{
	QJsonObject settings = ctx_.exportSettings ? *ctx_.exportSettings : QJsonObject();
	for (const CoverControls *c : {&variationCover_, &sparkCover_}) {
		if (!c->box) {
			continue;
		}
		const QString key = c->key + QLatin1Char('/');
		const auto cover = readCoverOptions(*c);
		settings.insert(key + QStringLiteral("prefix"), cover.prefix);
		settings.insert(key + QStringLiteral("suffix"), cover.suffix);
		settings.insert(key + QStringLiteral("start"), cover.start);
		settings.insert(key + QStringLiteral("digits"), cover.digits);
		settings.insert(key + QStringLiteral("number"), cover.includeNumber);
		settings.insert(key + QStringLiteral("firstFrame"), cover.firstFrame);
		settings.insert(key + QStringLiteral("enabled"), cover.enabled);
	}
	settings.insert(QStringLiteral("folder"), folder());
	settings.insert(QStringLiteral("format"), int(format()));
	if (batchOpen_)
		settings.insert(QStringLiteral("batchOpenFolder"), batchOpen_->isChecked());
	settings.insert(QStringLiteral("resHeight"), resCombo_->currentData().toInt());
	if (ctx_.exportSettings || ctx_.editDefaults) {
		settings.insert(QStringLiteral("customW"), customW_->value());
		settings.insert(QStringLiteral("customH"), customH_->value());
	}
	settings.insert(QStringLiteral("fps"), frameRate());
	settings.insert(QStringLiteral("crf"), videoCrf());
	settings.insert(QStringLiteral("gifFps"), gifFps());
	settings.insert(QStringLiteral("gifColors"), gifColors());
	settings.insert(QStringLiteral("gifDither"), gifDither());
	settings.insert(QStringLiteral("gifLoop"), gifLoop());
	if (ctx_.canKeepAudio || !ctx_.exportSettings)
		settings.insert(QStringLiteral("keepAudio"), keepAudio());
	settings.insert(QStringLiteral("effort"), int(effort()));
	settings.insert(QStringLiteral("chroma444"), chroma444());
	return settings;
}

void ExportOptionsDialog::saveRemembered() const
{
	QSettings s;
	s.beginGroup(QLatin1String(kGroup));
	const QJsonObject values = settingsForNextExport();
	for (auto it = values.constBegin(); it != values.constEnd(); ++it)
		s.setValue(it.key(), it.value().toVariant());
}

QString ExportOptionsDialog::fileName() const
{
	return nameEdit_->text().trimmed();
}

QString ExportOptionsDialog::folder() const
{
	const QString f = folderEdit_->text().trimmed();
	return f.isEmpty() ? ctx_.defaultFolder : QDir::fromNativeSeparators(f);
}

QString ExportOptionsDialog::outputPath() const
{
	QString name = fileName();
	if (name.isEmpty())
		name = ctx_.defaultName;
	return folder() + QLatin1Char('/') + name + QLatin1Char('.') +
	       ClipExporter::extensionFor(format());
}

ClipExporter::Format ExportOptionsDialog::format() const
{
	return ClipExporter::Format(formatCombo_->currentData().toInt());
}

int ExportOptionsDialog::gifFps() const
{
	return gifFpsSpin_->value();
}

int ExportOptionsDialog::gifColors() const
{
	return gifColorsCombo_->currentData().toInt();
}

bool ExportOptionsDialog::gifDither() const
{
	return gifDitherCheck_->isChecked();
}

bool ExportOptionsDialog::gifLoop() const
{
	return gifLoopCheck_->isChecked();
}

ClipExporter::Options::Effort ExportOptionsDialog::effort() const
{
	return ClipExporter::Options::Effort(effortCombo_->currentData().toInt());
}

bool ExportOptionsDialog::chroma444() const
{
	return chroma444Check_->isChecked() && format() != ClipExporter::Format::WebM;
}

int ExportOptionsDialog::videoCrf() const
{
	return crfForSlider(qualitySlider_->value());
}

bool ExportOptionsDialog::keepAudio() const
{
	return audioCheck_->isChecked() && ctx_.canKeepAudio;
}

} // namespace harpia
