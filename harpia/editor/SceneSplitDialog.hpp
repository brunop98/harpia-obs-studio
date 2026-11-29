#pragma once

#include "timeline/SceneSplit.hpp"

#include <QDialog>

#include <atomic>
#include <thread>

class QCloseEvent;
class QDoubleSpinBox;
class QLabel;
class QProgressBar;
class QPushButton;
class QSlider;
class QTableView;
class QTimer;

namespace harpia {

class PreviewDecoder;
class SceneSplitFrame;
class SceneSplitTable;

class SceneSplitDialog : public QDialog {
public:
	SceneSplitDialog(const QString &path, const TlClip &clip, qint64 minPartMs, QWidget *parent = nullptr);
	~SceneSplitDialog() override;

	const QVector<SceneSplitPart> &parts() const;
	void accept() override;
	void reject() override;

protected:
	void closeEvent(QCloseEvent *event) override;

private:
	void startAnalysis();
	void finishAnalysis(QVector<qint64> cuts, const QString &error);
	void clearReview();
	void selectPart(int row);
	void showPreviewAt(int position);

	QString path_;
	TlClip clip_;
	qint64 minPartMs_;
	std::atomic<bool> cancel_{false};
	std::thread worker_;
	bool busy_ = false;
	bool closing_ = false;
	TlSpan previewRange_;
	qint64 previewMs_ = -1;

	QDoubleSpinBox *threshold_ = nullptr;
	QPushButton *analyze_ = nullptr;
	QPushButton *apply_ = nullptr;
	QPushButton *cancelButton_ = nullptr;
	QLabel *status_ = nullptr;
	QProgressBar *progress_ = nullptr;
	QTableView *table_ = nullptr;
	SceneSplitTable *parts_ = nullptr;
	SceneSplitFrame *preview_ = nullptr;
	PreviewDecoder *decoder_ = nullptr;
	QLabel *previewTime_ = nullptr;
	QSlider *scrub_ = nullptr;
	QTimer *previewTimeout_ = nullptr;
};

} // namespace harpia
