#pragma once

// The Subtitles window: pick a language, tune how words are grouped and how
// the captions look, press Generate, and the selected clips' speech becomes
// caption clips on the timeline.
//
// The dialog owns the whole job -- audio preparation, one request per chunk,
// grouping, clip building -- and hands the finished clips back through
// captionsReady(). The editor window then puts them on a lane as one undo
// step. Splitting it this way keeps every network and file detail out of the
// editor window, which is already the largest file in the tree.

#include "../timeline/TimelineModel.hpp"
#include "AudioForSpeech.hpp"
#include "SpeechProviders.hpp"
#include "Transcript.hpp"

#include <QDialog>
#include <QImage>
#include <QVector>

class QCheckBox;
class QGroupBox;
class QComboBox;
class QDoubleSpinBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QSpinBox;
class QTimer;

namespace harpia {

class SpeechTranscriber;

class SubtitleDialog : public QDialog {
	Q_OBJECT
public:
	// One media clip whose speech is wanted, with the file its audio is in.
	struct Target {
		TlClip media;
		QString path;
		QString name; // for the progress line
	};

	explicit SubtitleDialog(QWidget *parent = nullptr);
	~SubtitleDialog() override;

	void setTargets(const QVector<Target> &targets);
	void setProjectStyle(const std::optional<TlText> &style);

	// The picture the preview draws captions over: the editor's current frame
	// and the project's canvas size, so text size and position read true.
	void setPreviewBackground(const QImage &frame, QSize canvas);

	// One preview frame: `text` styled by `look`, drawn over `bg` with the same
	// code the export uses, on a canvas of `canvas` shrunk to fit `box`.
	// Exposed for the test.
	static QImage renderPreview(const QImage &bg, QSize canvas, const SubtitleLook &look, const QString &text,
				    QSize box);
	// What the preview shows at animation step `step`: the sample sentence cut
	// into captions by `rule`, then shown the way `mode` shows them (whole
	// phrase, the current word, or the words so far). Exposed for the test.
	static QString previewText(const QString &sentence, const GroupRule &rule, SubtitleMode mode, int step);
	static QString sampleSentence(const QString &languageCode);

	// What the controls say right now (also saved in settings on Generate).
	GroupRule groupRule() const;
	SubtitleLook look() const;
	QString languageCode() const; // "" = detect
	SpeechProvider provider() const;

	// The languages offered, as (label, ISO code). Exposed for the test.
	static QVector<QPair<QString, QString>> languages();

signals:
	// Caption clips, already aligned to the timeline, for every target in
	// order. Emitted once, after the last chunk of the last target.
	void captionsReady(const QVector<TlClip> &clips, const QString &summary);

private:
	void buildUi();
	void loadSettings();
	void saveSettings();
	void startJob();
	void nextChunk();
	void finishJob(const QString &error);
	void setBusy(bool on);
	void updatePreview();
	void refreshProvider(); // key hint, link and saved-key line for the picked service
	QString currentKey() const;
	// Save what is typed in the key box as `p`'s key, and empty the box when it
	// saved. Runs on Save key, on leaving the box, on switching service and on
	// Generate -- a key typed once is a key kept.
	bool storeTypedKey(SpeechProvider p);

	QVector<Target> targets_;
	SpeechTranscriber *transcriber_ = nullptr;
	std::optional<TlText> projectStyle_;

	// Job state.
	int targetIdx_ = -1;
	QVector<SpeechAudioChunk> chunks_;  // the current target's audio pieces
	int chunkIdx_ = 0;
	QVector<ClipWordTime> words_;  // the current target's words, source time
	QVector<TlClip> out_;
	QString workDir_;
	int wordsTotal_ = 0;

	// Controls.
	QComboBox *provider_ = nullptr;
	SpeechProvider keyFor_ = SpeechProvider::OpenAI; // the service the key box is showing
	QGroupBox *service_ = nullptr;
	QLabel *about_ = nullptr;
	QLabel *getKey_ = nullptr;
	QComboBox *language_ = nullptr;
	QLineEdit *apiKey_ = nullptr;
	QLabel *keyState_ = nullptr;
	QSpinBox *maxWords_ = nullptr;
	QDoubleSpinBox *maxSeconds_ = nullptr;
	QSpinBox *pauseMs_ = nullptr;
	QSpinBox *maxChars_ = nullptr;
	QComboBox *position_ = nullptr;
	QSpinBox *fontPx_ = nullptr;
	QCheckBox *bold_ = nullptr;
	QCheckBox *box_ = nullptr;
	QComboBox *mode_ = nullptr;
	QLabel *status_ = nullptr;
	QLabel *preview_ = nullptr;
	QTimer *previewTimer_ = nullptr;
	int previewStep_ = 0;
	QImage previewBg_;
	QSize previewCanvas_ = QSize(1920, 1080);
	QPushButton *go_ = nullptr;
	QPushButton *cancel_ = nullptr;
};

} // namespace harpia
