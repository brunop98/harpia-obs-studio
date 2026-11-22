#include "AudioLibRemoteServerPreview.hpp"

#include "AudioLibRemoteServer.hpp"
#include "../TimelineAudio.hpp"
#include "../VoiceoverMixer.hpp"

#include <QAudioDevice>
#include <QAudioSink>
#include <QIODevice>
#include <QMediaDevices>
#include <QMutex>
#include <QNetworkProxy>
#include <QThread>

extern "C" {
#include <libavformat/avio.h>
#include <libavutil/error.h>
#include <libavutil/mem.h>
}

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <utility>

namespace harpia {
namespace {

constexpr qint64 kPreviewMs = 15000;
constexpr qint64 kPrebufferBytes = TimelineAudio::kRate / 10 * TimelineAudio::kChannels * sizeof(float);

// FFmpeg can seek to a container's metadata near the end without reading the
// audio in between. Only the latest HTTP range is held in memory.
class RangedAudioInput {
public:
	explicit RangedAudioInput(AudioLibRemoteServer::ReadPreviewRange source) : source_(std::move(source))
	{
		network_.setProxy(QNetworkProxy(QNetworkProxy::NoProxy));
		network_.setAutoDeleteReplies(true);
	}

	void decode(const std::function<bool(const float *, size_t)> &consume)
	{
		if (!loadRange(0))
			return;
		constexpr int ioBufferBytes = 32 * 1024;
		auto *buffer = static_cast<uint8_t *>(av_malloc(ioBufferBytes));
		if (!buffer)
			return;
		auto *io = avio_alloc_context(
			buffer, ioBufferBytes, 0, this,
			[](void *self, uint8_t *out, int count) { return static_cast<RangedAudioInput *>(self)->read(out, count); },
			nullptr, [](void *self, int64_t offset, int whence) -> int64_t {
				return static_cast<RangedAudioInput *>(self)->seek(offset, whence);
			});
		if (!io) {
			av_free(buffer);
			return;
		}
		VoiceoverMixer::decodePreview(*io, kPreviewMs, consume);
		av_freep(&io->buffer);
		avio_context_free(&io);
	}

	const AudioLibRemoteServer::Failure &failure() const { return failure_; }

private:
	bool loadRange(qint64 start)
	{
		if (QThread::currentThread()->isInterruptionRequested() || !failure_.message.isEmpty())
			return false;
		auto result = source_(network_, start);
		if (!result.failure.message.isEmpty()) {
			failure_ = std::move(result.failure);
			return false;
		}
		if (size_ != 0 && size_ != result.size) {
			failure_.message = QStringLiteral("The audio file changed during the XA1 preview.");
			return false;
		}
		size_ = result.size;
		rangeStart_ = start;
		bytes_ = std::move(result.bytes);
		return !bytes_.isEmpty();
	}

	int read(uint8_t *out, int count)
	{
		if (QThread::currentThread()->isInterruptionRequested())
			return AVERROR_EXIT;
		if (position_ == size_)
			return AVERROR_EOF;
		if ((position_ < rangeStart_ || position_ - rangeStart_ >= bytes_.size()) && !loadRange(position_))
			return AVERROR(EIO);
		const qint64 offset = position_ - rangeStart_;
		const int length = int(std::min<qint64>(count, bytes_.size() - offset));
		std::memcpy(out, bytes_.constData() + offset, size_t(length));
		position_ += length;
		return length;
	}

	qint64 seek(qint64 offset, int whence)
	{
		whence &= ~AVSEEK_FORCE;
		if (whence == AVSEEK_SIZE)
			return size_;
		qint64 base = 0;
		switch (whence) {
		case SEEK_SET: break;
		case SEEK_CUR: base = position_; break;
		case SEEK_END: base = size_; break;
		default: return AVERROR(EINVAL);
		}
		if (offset < -base || offset > size_ - base)
			return AVERROR(EINVAL);
		position_ = base + offset;
		return position_;
	}

	AudioLibRemoteServer::ReadPreviewRange source_;
	QNetworkAccessManager network_;
	AudioLibRemoteServer::Failure failure_;
	QByteArray bytes_;
	qint64 size_ = 0;
	qint64 position_ = 0;
	qint64 rangeStart_ = 0;
};

} // namespace

struct AudioLibRemoteServerPreview::DecodeJob {
	QMutex mutex;
	QByteArray pcm;
	AudioLibRemoteServer::Failure failure;
	bool done = false;
};

AudioLibRemoteServerPreview::AudioLibRemoteServerPreview(QObject *parent) : QObject(parent)
{
	pump_.setInterval(15);
	connect(&pump_, &QTimer::timeout, this, &AudioLibRemoteServerPreview::pumpAudio);
}

AudioLibRemoteServerPreview::~AudioLibRemoteServerPreview()
{
	stop();
}

void AudioLibRemoteServerPreview::start(const AudioLibRemoteServerSound &sound)
{
	stop();
	auto source = AudioLibRemoteServer::shared().previewSource(sound);
	if (!source) {
		fail(QStringLiteral("This sound is from a different XA1 connection. Refresh the catalog."));
		return;
	}
	QAudioFormat format;
	format.setSampleRate(TimelineAudio::kRate);
	format.setChannelCount(TimelineAudio::kChannels);
	format.setSampleFormat(QAudioFormat::Float);
	const auto device = QMediaDevices::defaultAudioOutput();
	if (device.isNull() || !device.isFormatSupported(format)) {
		fail(QStringLiteral("No audio output device for this preview."));
		return;
	}
	sink_ = std::make_unique<QAudioSink>(device, format);
	sink_->setBufferSize(2 * kPrebufferBytes);
	sink_->setVolume(0.9);
	job_ = std::make_shared<DecodeJob>();
	auto *worker = QThread::create([job = job_, source = std::move(source)]() mutable {
		RangedAudioInput input(std::move(source));
		input.decode([&job](const float *samples, size_t count) {
			if (QThread::currentThread()->isInterruptionRequested())
				return false;
			QMutexLocker lock(&job->mutex);
			job->pcm.append(reinterpret_cast<const char *>(samples), qsizetype(count * sizeof(float)));
			return true;
		});
		QMutexLocker lock(&job->mutex);
		job->failure = input.failure();
		job->done = true;
	});
	worker_ = worker;
	connect(worker, &QThread::finished, worker, &QObject::deleteLater);
	worker->start();
	pump_.start();
}

void AudioLibRemoteServerPreview::stop()
{
	pump_.stop();
	if (worker_)
		worker_->requestInterruption();
	worker_.clear();
	job_.reset();
	output_.clear();
	if (sink_)
		sink_->reset();
	sink_.reset();
	sentBytes_ = 0;
}

void AudioLibRemoteServerPreview::pumpAudio()
{
	qint64 total = 0;
	bool done = false;
	AudioLibRemoteServer::Failure failure;
	{
		QMutexLocker lock(&job_->mutex);
		total = job_->pcm.size();
		done = job_->done;
		failure = job_->failure;
	}
	if (!failure.message.isEmpty()) {
		fail(failure.message, failure.report);
		return;
	}
	if (done && total == 0) {
		fail(QStringLiteral("Could not decode this sound."));
		return;
	}
	if (!output_ && (done || total >= kPrebufferBytes))
		output_ = sink_->start();
	if ((sink_->error() != QAudio::NoError && sink_->state() != QAudio::IdleState) || (!output_ && sentBytes_ > 0)) {
		fail(QStringLiteral("Could not play audio on the output device."));
		return;
	}
	if (!output_)
		return;

	const qint64 count = std::min<qint64>(sink_->bytesFree(), total - sentBytes_);
	if (count > 0) {
		QByteArray next;
		{
			QMutexLocker lock(&job_->mutex);
			next = job_->pcm.mid(sentBytes_, count);
		}
		const qint64 written = output_->write(next);
		if (written < 0) {
			fail(QStringLiteral("Could not play audio on the output device."));
			return;
		}
		const bool first = sentBytes_ == 0 && written > 0;
		sentBytes_ += written;
		if (first)
			emit started();
	} else if (done && total == sentBytes_ && sink_->state() == QAudio::IdleState) {
		stop();
		emit finished();
	}
}

void AudioLibRemoteServerPreview::fail(const QString &message, const QString &report)
{
	stop();
	emit failed(message, report);
}

} // namespace harpia
