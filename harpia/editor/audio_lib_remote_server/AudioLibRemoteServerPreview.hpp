#pragma once

#include "AudioLibRemoteServerSound.hpp"

#include <QObject>
#include <QPointer>
#include <QTimer>
#include <memory>

class QAudioSink;
class QIODevice;
class QThread;

namespace harpia {

class AudioLibRemoteServerPreview : public QObject {
	Q_OBJECT
public:
	explicit AudioLibRemoteServerPreview(QObject *parent = nullptr);
	~AudioLibRemoteServerPreview() override;

	void start(const AudioLibRemoteServerSound &sound);
	void stop();
	bool isActive() const { return bool(job_); }

signals:
	void started();
	void finished();
	void failed(const QString &message, const QString &report);

private:
	struct DecodeJob;
	void pumpAudio();
	void fail(const QString &message, const QString &report = {});

	QTimer pump_;
	QPointer<QThread> worker_;
	std::shared_ptr<DecodeJob> job_;
	std::unique_ptr<QAudioSink> sink_;
	QPointer<QIODevice> output_;
	qint64 sentBytes_ = 0;
};

} // namespace harpia
