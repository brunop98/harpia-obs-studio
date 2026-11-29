#include "SceneSplitDialog.hpp"

#include "PreviewDecoder.hpp"
#include "SceneDetector.hpp"
#include "TimeText.hpp"

#include <QAbstractTableModel>
#include <QCloseEvent>
#include <QDoubleSpinBox>
#include <QFileInfo>
#include <QHeaderView>
#include <QItemSelectionModel>
#include <QLabel>
#include <QPainter>
#include <QProgressBar>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSlider>
#include <QTableView>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <exception>
#include <limits>
#include <utility>

namespace harpia {

namespace {
constexpr int kPreviewSource = 1;
constexpr int kPreviewWidth = 960;
constexpr int kPreviewHeight = 540;
} // namespace

class SceneSplitTable : public QAbstractTableModel {
public:
	using QAbstractTableModel::QAbstractTableModel;

	void setParts(QVector<SceneSplitPart> parts)
	{
		beginResetModel();
		parts_ = std::move(parts);
		endResetModel();
	}
	const QVector<SceneSplitPart> &parts() const { return parts_; }

	int rowCount(const QModelIndex &parent) const override { return parent.isValid() ? 0 : int(parts_.size()); }
	int columnCount(const QModelIndex &parent) const override { return parent.isValid() ? 0 : 4; }
	QVariant data(const QModelIndex &index, int role) const override
	{
		if (!index.isValid() || index.row() >= parts_.size()) {
			return {};
		}
		if (role == Qt::TextAlignmentRole) {
			return int(Qt::AlignCenter);
		}
		if (role != Qt::DisplayRole) {
			return {};
		}
		const SceneSplitPart &part = parts_[index.row()];
		switch (index.column()) {
		case 0:
			return index.row() + 1;
		case 1:
			return timeTextMs(part.source.fromMs);
		case 2:
			return timeTextMs(part.source.toMs);
		case 3:
			return timeTextMs(part.timeline.durationMs());
		default:
			return {};
		}
	}
	QVariant headerData(int section, Qt::Orientation orientation, int role) const override
	{
		if (orientation != Qt::Horizontal || role != Qt::DisplayRole) {
			return {};
		}
		switch (section) {
		case 0:
			return QStringLiteral("Part");
		case 1:
			return QStringLiteral("Source in");
		case 2:
			return QStringLiteral("Source out");
		case 3:
			return QStringLiteral("Timeline length");
		default:
			return {};
		}
	}

private:
	QVector<SceneSplitPart> parts_;
};

class SceneSplitFrame : public QWidget {
public:
	using QWidget::QWidget;

	void showFrame(const QImage &image, const QString &message = {})
	{
		image_ = image;
		message_ = message;
		update();
	}

protected:
	void paintEvent(QPaintEvent *) override
	{
		QPainter painter(this);
		painter.fillRect(rect(), QColor(0x0b, 0x0d, 0x10));
		if (image_.isNull()) {
			painter.setPen(QColor(0xce, 0xd2, 0xd8));
			painter.drawText(rect().adjusted(14, 0, -14, 0), Qt::AlignCenter | Qt::TextWordWrap, message_);
			return;
		}
		const QSize fit = image_.size().scaled(size(), Qt::KeepAspectRatio);
		const QRect target(QPoint((width() - fit.width()) / 2, (height() - fit.height()) / 2), fit);
		painter.setRenderHint(QPainter::SmoothPixmapTransform);
		painter.drawImage(target, image_);
	}

private:
	QImage image_;
	QString message_;
};

SceneSplitDialog::SceneSplitDialog(const QString &path, const TlClip &clip, qint64 minPartMs, QWidget *parent)
	: QDialog(parent),
	  path_(path),
	  clip_(clip),
	  minPartMs_(minPartMs)
{
	setObjectName(QStringLiteral("sceneSplitDialog"));
	setWindowTitle(QStringLiteral("Auto Split with FFmpeg"));
	setWindowModality(Qt::WindowModal);
	setMinimumSize(760, 410);
	resize(1000, 550);

	auto *layout = new QVBoxLayout(this);
	layout->setContentsMargins(16, 14, 16, 14);
	layout->setSpacing(10);
	auto *options = new QHBoxLayout;
	auto *source = new QLabel(QFileInfo(path_).fileName(), this);
	source->setTextFormat(Qt::PlainText);
	source->setToolTip(path_);
	source->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
	QFont sourceFont = source->font();
	sourceFont.setWeight(QFont::DemiBold);
	source->setFont(sourceFont);
	options->addWidget(source, 1);
	auto *thresholdLabel = new QLabel(QStringLiteral("Scene threshold"), this);
	options->addWidget(thresholdLabel);
	threshold_ = new QDoubleSpinBox(this);
	threshold_->setObjectName(QStringLiteral("autoSplitThreshold"));
	threshold_->setRange(0.0, 1.0);
	threshold_->setDecimals(2);
	threshold_->setSingleStep(0.05);
	threshold_->setValue(0.40);
	threshold_->setKeyboardTracking(false);
	threshold_->setToolTip(QStringLiteral("A lower threshold detects more scene changes."));
	thresholdLabel->setBuddy(threshold_);
	options->addWidget(threshold_);
	analyze_ = new QPushButton(QStringLiteral("Analyze"), this);
	analyze_->setObjectName(QStringLiteral("autoSplitAnalyze"));
	analyze_->setAutoDefault(false);
	options->addWidget(analyze_);
	layout->addLayout(options);

	auto *review = new QHBoxLayout;
	review->setSpacing(14);
	auto *previewBox = new QVBoxLayout;
	auto *partBox = new QVBoxLayout;
	review->addLayout(previewBox, 3);
	review->addLayout(partBox, 2);
	layout->addLayout(review, 1);

	previewBox->addWidget(new QLabel(QStringLiteral("Part preview"), this));
	preview_ = new SceneSplitFrame(this);
	preview_->setAccessibleName(QStringLiteral("Selected part video preview"));
	preview_->setMinimumSize(320, 180);
	previewBox->addWidget(preview_, 1);
	auto *transport = new QHBoxLayout;
	scrub_ = new QSlider(Qt::Horizontal, this);
	scrub_->setObjectName(QStringLiteral("autoSplitScrub"));
	scrub_->setAccessibleName(QStringLiteral("Scrub the selected part"));
	scrub_->setToolTip(QStringLiteral("Scrub through the selected part."));
	transport->addWidget(scrub_, 1);
	previewTime_ = new QLabel(this);
	previewTime_->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
	transport->addWidget(previewTime_);
	previewBox->addLayout(transport);

	partBox->addWidget(new QLabel(QStringLiteral("Proposed parts"), this));
	table_ = new QTableView(this);
	table_->setObjectName(QStringLiteral("autoSplitParts"));
	table_->setAccessibleName(QStringLiteral("Proposed video parts"));
	parts_ = new SceneSplitTable(this);
	table_->setModel(parts_);
	table_->setMinimumWidth(330);
	table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
	table_->setSelectionBehavior(QAbstractItemView::SelectRows);
	table_->setSelectionMode(QAbstractItemView::SingleSelection);
	table_->setAlternatingRowColors(true);
	table_->setShowGrid(false);
	table_->verticalHeader()->hide();
	table_->verticalHeader()->setDefaultSectionSize(30);
	table_->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
	table_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Fixed);
	table_->setColumnWidth(0, 44);
	partBox->addWidget(table_, 1);

	progress_ = new QProgressBar(this);
	progress_->setObjectName(QStringLiteral("autoSplitProgress"));
	progress_->hide();
	layout->addWidget(progress_);
	auto *footer = new QHBoxLayout;
	status_ = new QLabel(this);
	status_->setObjectName(QStringLiteral("autoSplitStatus"));
	status_->setWordWrap(true);
	status_->setTextFormat(Qt::PlainText);
	footer->addWidget(status_, 1);
	cancelButton_ = new QPushButton(QStringLiteral("Cancel"), this);
	footer->addWidget(cancelButton_);
	apply_ = new QPushButton(QStringLiteral("Apply split"), this);
	apply_->setObjectName(QStringLiteral("autoSplitApply"));
	apply_->setDefault(true);
	footer->addWidget(apply_);
	layout->addLayout(footer);

	decoder_ = new PreviewDecoder(this, qint64(48) << 20);
	decoder_->setSource(kPreviewSource, path_);
	previewTimeout_ = new QTimer(this);
	previewTimeout_->setSingleShot(true);
	previewTimeout_->setInterval(8000);
	connect(previewTimeout_, &QTimer::timeout, this,
		[this]() { preview_->showFrame({}, QStringLiteral("Frame preview unavailable.")); });
	connect(decoder_, &PreviewDecoder::frameReady, this, [this](int, qint64 ms) {
		if (previewMs_ == ms) {
			showPreviewAt(scrub_->value());
		}
	});
	connect(table_->selectionModel(), &QItemSelectionModel::currentRowChanged, this,
		[this](const QModelIndex &row) { selectPart(row.row()); });
	connect(scrub_, &QSlider::valueChanged, this, &SceneSplitDialog::showPreviewAt);
	connect(threshold_, &QDoubleSpinBox::valueChanged, this, [this]() {
		clearReview();
		status_->setText(QStringLiteral("Analyze with the new threshold to update the preview."));
	});
	connect(analyze_, &QPushButton::clicked, this, &SceneSplitDialog::startAnalysis);
	connect(cancelButton_, &QPushButton::clicked, this, &SceneSplitDialog::reject);
	connect(apply_, &QPushButton::clicked, this, &SceneSplitDialog::accept);
	clearReview();
	QTimer::singleShot(0, this, &SceneSplitDialog::startAnalysis);
}

SceneSplitDialog::~SceneSplitDialog()
{
	cancel_.store(true);
	if (worker_.joinable()) {
		worker_.join();
	}
}

const QVector<SceneSplitPart> &SceneSplitDialog::parts() const
{
	return parts_->parts();
}

void SceneSplitDialog::clearReview()
{
	parts_->setParts({});
	apply_->setEnabled(false);
	selectPart(-1);
}

void SceneSplitDialog::startAnalysis()
{
	if (busy_ || closing_) {
		return;
	}
	threshold_->interpretText();
	clearReview();
	busy_ = true;
	cancel_.store(false);
	threshold_->setEnabled(false);
	analyze_->setEnabled(false);
	status_->setText(QStringLiteral("Detecting scene changes with FFmpeg…"));
	preview_->showFrame({}, QStringLiteral("Preparing the split preview…"));
	progress_->setValue(0);
	progress_->show();
	const double threshold = threshold_->value();
	worker_ = std::thread([this, threshold]() {
		QString error;
		QVector<qint64> cuts;
		try {
			cuts = SceneDetector::detect(
				path_, clip_.srcStartMs, clip_.srcEndMs, threshold, &cancel_,
				[this](int percent) {
					QMetaObject::invokeMethod(
						progress_, [bar = progress_, percent]() { bar->setValue(percent); },
						Qt::QueuedConnection);
				},
				&error);
		} catch (const std::exception &) {
			error = QStringLiteral("Could not analyze the video for scene changes.");
		}
		QMetaObject::invokeMethod(
			this,
			[this, cuts = std::move(cuts), error]() mutable { finishAnalysis(std::move(cuts), error); },
			Qt::QueuedConnection);
	});
}

void SceneSplitDialog::finishAnalysis(QVector<qint64> cuts, const QString &error)
{
	worker_.join();
	busy_ = false;
	if (closing_) {
		QDialog::reject();
		return;
	}
	progress_->hide();
	threshold_->setEnabled(true);
	analyze_->setEnabled(true);
	if (!error.isEmpty()) {
		preview_->showFrame({}, QStringLiteral("No split preview available."));
		status_->setText(error);
		return;
	}
	parts_->setParts(planSceneSplit(clip_, std::move(cuts), minPartMs_));
	if (!parts().isEmpty()) {
		table_->setCurrentIndex(parts_->index(0, 0));
	}
	apply_->setEnabled(parts().size() > 1);
	status_->setText(parts().size() > 1
				 ? QStringLiteral("%1 parts. Select a row to preview it.").arg(parts().size())
				 : QStringLiteral("No usable cuts at this threshold. Try a lower value."));
}

void SceneSplitDialog::selectPart(int row)
{
	previewTimeout_->stop();
	decoder_->cancelPending();
	previewMs_ = -1;
	previewRange_ = row >= 0 && row < parts().size() ? parts()[row].source : TlSpan{};
	// Leave room for FrameSeeker's millisecond of rounding slack at the end.
	if (previewRange_.durationMs() > 1) {
		--previewRange_.toMs;
	}
	scrub_->setEnabled(previewRange_.isValid());
	if (!previewRange_.isValid()) {
		preview_->showFrame({}, QStringLiteral("Select a proposed part to see its footage."));
		previewTime_->clear();
		return;
	}
	const QSignalBlocker blocker(scrub_);
	scrub_->setRange(0, int(std::min<qint64>(previewRange_.durationMs() - 1, std::numeric_limits<int>::max())));
	scrub_->setValue(0);
	scrub_->setSingleStep(33);
	scrub_->setPageStep(std::max(1, scrub_->maximum() / 10));
	showPreviewAt(0);
}

void SceneSplitDialog::showPreviewAt(int position)
{
	if (!previewRange_.isValid()) {
		return;
	}
	const qint64 lastOffset = previewRange_.durationMs() - 1;
	const qint64 offset = lastOffset > scrub_->maximum()
				      ? std::llround(double(position) / scrub_->maximum() * lastOffset)
				      : position;
	previewMs_ = previewRange_.fromMs + offset;
	previewTime_->setText(timeTextMs(previewMs_));
	bool exact = false;
	const QImage image = decoder_->frame(kPreviewSource, previewMs_, kPreviewWidth, kPreviewHeight, &exact);
	if (exact) {
		previewTimeout_->stop();
		preview_->showFrame(image);
	} else {
		preview_->showFrame({}, QStringLiteral("Loading frame…"));
		previewTimeout_->start();
	}
}

void SceneSplitDialog::accept()
{
	if (!busy_ && !closing_ && parts().size() > 1) {
		QDialog::accept();
	}
}

void SceneSplitDialog::reject()
{
	closing_ = true;
	if (!busy_) {
		QDialog::reject();
		return;
	}
	cancel_.store(true);
	cancelButton_->setEnabled(false);
	status_->setText(QStringLiteral("Canceling scene detection…"));
}

void SceneSplitDialog::closeEvent(QCloseEvent *event)
{
	if (busy_) {
		event->ignore();
		reject();
		return;
	}
	QDialog::closeEvent(event);
}

} // namespace harpia
