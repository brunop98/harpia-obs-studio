#include "SceneDetector.hpp"

#include <QScopeGuard>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavformat/avformat.h>
}

#include <algorithm>
#include <cerrno>
#include <cstdio>

namespace harpia {

QVector<qint64> SceneDetector::detect(const QString &path, qint64 fromMs, qint64 toMs, double threshold,
				      std::atomic<bool> *cancel, const std::function<void(int)> &progress, QString *err)
{
	if (err) {
		err->clear();
	}
	const auto canceled = [cancel]() {
		return cancel && cancel->load();
	};
	const auto fail = [&](const char *message) -> QVector<qint64> {
		if (err && !canceled()) {
			*err = QString::fromUtf8(message);
		}
		return {};
	};
	if (fromMs < 0 || toMs <= fromMs) {
		return fail("This clip has no video range to analyze.");
	}
	if (canceled()) {
		return {};
	}

	AVFormatContext *fmt = avformat_alloc_context();
	AVCodecContext *decoder = nullptr;
	AVFilterGraph *graph = nullptr;
	AVPacket *packet = nullptr;
	AVFrame *frame = nullptr;
	AVFrame *selected = nullptr;
	const auto cleanup = qScopeGuard([&]() {
		av_frame_free(&selected);
		av_frame_free(&frame);
		av_packet_free(&packet);
		avfilter_graph_free(&graph);
		avcodec_free_context(&decoder);
		avformat_close_input(&fmt);
	});
	if (!fmt) {
		return fail("Could not allocate the video reader.");
	}
	fmt->interrupt_callback = {[](void *opaque) -> int {
					   const auto *flag = static_cast<const std::atomic<bool> *>(opaque);
					   return flag && flag->load();
				   },
				   cancel};
	if (avformat_open_input(&fmt, path.toUtf8().constData(), nullptr, nullptr) < 0) {
		return fail("Could not open the video.");
	}
	if (avformat_find_stream_info(fmt, nullptr) < 0) {
		return fail("Could not read the video streams.");
	}
	const int videoIndex = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
	if (videoIndex < 0) {
		return fail("No video stream found.");
	}
	const AVStream *stream = fmt->streams[videoIndex];
	const AVCodec *codec = avcodec_find_decoder(stream->codecpar->codec_id);
	decoder = codec ? avcodec_alloc_context3(codec) : nullptr;
	if (!decoder || avcodec_parameters_to_context(decoder, stream->codecpar) < 0) {
		return fail("Could not initialize the video decoder.");
	}
	decoder->pkt_timebase = stream->time_base;
	decoder->thread_count = 0;
	if (avcodec_open2(decoder, codec, nullptr) < 0) {
		return fail("Could not open the video decoder.");
	}
	packet = av_packet_alloc();
	frame = av_frame_alloc();
	selected = av_frame_alloc();
	if (!packet || !frame || !selected) {
		return fail("Could not allocate video frames for analysis.");
	}

	const AVRational timeBase = stream->time_base;
	const AVRational milliseconds{1, 1000};
	if (fromMs > 0) {
		av_seek_frame(fmt, videoIndex, av_rescale_q_rnd(fromMs, milliseconds, timeBase, AV_ROUND_DOWN),
			      AVSEEK_FLAG_BACKWARD);
	}

	// Initialize the filter from a decoded frame so its actual pixel format
	// is known. Start scoring at the trim, with no scene from before it.
	AVFilterContext *source = nullptr, *sink = nullptr;
	const QByteArray expression = "gt(scene," + QByteArray::number(threshold, 'f', 6) + ')';
	int width = 0, height = 0, pixelFormat = -1;
	auto buildGraph = [&]() {
		avfilter_graph_free(&graph);
		graph = avfilter_graph_alloc();
		if (!graph) {
			return false;
		}
		width = frame->width;
		height = frame->height;
		pixelFormat = frame->format;
		const AVRational sar = frame->sample_aspect_ratio.num ? frame->sample_aspect_ratio : AVRational{1, 1};
		char args[256];
		std::snprintf(args, sizeof(args), "video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=%d/%d",
			      frame->width, frame->height, frame->format, timeBase.num, timeBase.den, sar.num, sar.den);
		AVFilterContext *select = nullptr;
		return avfilter_graph_create_filter(&source, avfilter_get_by_name("buffer"), "in", args, nullptr,
						    graph) >= 0 &&
		       avfilter_graph_create_filter(&select, avfilter_get_by_name("select"), "scene",
						    expression.constData(), nullptr, graph) >= 0 &&
		       avfilter_graph_create_filter(&sink, avfilter_get_by_name("buffersink"), "out", nullptr, nullptr,
						    graph) >= 0 &&
		       avfilter_link(source, 0, select, 0) >= 0 && avfilter_link(select, 0, sink, 0) >= 0 &&
		       avfilter_graph_config(graph, nullptr) >= 0;
	};

	QVector<qint64> cuts;
	int lastProgress = 0;
	bool finished = false;
	bool decodedFrame = false;
	const char *error = "Could not decode the video for scene detection.";
	auto drainDecoder = [&]() {
		while (!canceled()) {
			const int result = avcodec_receive_frame(decoder, frame);
			if (result < 0) {
				return result == AVERROR(EAGAIN) || result == AVERROR_EOF;
			}
			decodedFrame = true;
			const int64_t pts = frame->best_effort_timestamp;
			if (pts == AV_NOPTS_VALUE) {
				continue;
			}
			const qint64 at = av_rescale_q(pts, timeBase, milliseconds);
			if (at >= toMs) {
				finished = true;
				return true;
			}
			if (at < fromMs) {
				continue;
			}
			if ((frame->width != width || frame->height != height || frame->format != pixelFormat) &&
			    !buildGraph()) {
				error = "Could not initialize FFmpeg scene detection for this video.";
				return false;
			}
			frame->pts = pts;
			if (av_buffersrc_add_frame_flags(source, frame, AV_BUFFERSRC_FLAG_KEEP_REF) < 0) {
				error = "FFmpeg could not analyze a frame for scene changes.";
				return false;
			}
			int filtered;
			while ((filtered = av_buffersink_get_frame(sink, selected)) >= 0) {
				if (selected->pts != AV_NOPTS_VALUE) {
					cuts.append(av_rescale_q(selected->pts, av_buffersink_get_time_base(sink),
								 milliseconds));
				}
				av_frame_unref(selected);
			}
			if (filtered != AVERROR(EAGAIN) && filtered != AVERROR_EOF) {
				error = "FFmpeg could not read the scene detection results.";
				return false;
			}
			const int percent = std::clamp(int(100.0 * double(at - fromMs) / double(toMs - fromMs)), 0, 99);
			if (progress && percent > lastProgress) {
				progress(percent);
				lastProgress = percent;
			}
		}
		return true;
	};

	int readResult = 0;
	while (!finished && !canceled() && (readResult = av_read_frame(fmt, packet)) >= 0) {
		const bool ok = packet->stream_index != videoIndex ||
				(avcodec_send_packet(decoder, packet) >= 0 && drainDecoder());
		av_packet_unref(packet);
		if (!ok) {
			return fail(error);
		}
	}
	if (canceled()) {
		return {};
	}
	if (!finished) {
		if (readResult != AVERROR_EOF) {
			return fail("Could not finish reading the video for scene detection.");
		}
		if (avcodec_send_packet(decoder, nullptr) < 0 || !drainDecoder()) {
			return fail(error);
		}
	}
	if (canceled()) {
		return {};
	}
	if (!decodedFrame) {
		return fail("Could not read any video frames.");
	}
	if (progress) {
		progress(100);
	}
	return cuts;
}

} // namespace harpia
