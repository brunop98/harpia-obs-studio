#pragma once

#include "FadeCurve.hpp"

#include <QString>

#include <atomic>
#include <functional>
#include <memory>
#include <vector>

struct AVIOContext;

namespace harpia {

// Post-process pass that mixes recorded narration takes onto an already-exported
// video's audio, in the sample domain (decode → mix floats → re-encode AAC →
// remux with the copied video). Sample-domain mixing keeps it deterministic and
// free of filter-graph path-escaping pitfalls, and makes the gain/fade/duck math
// testable. Video is stream-copied — only the audio is rebuilt.
class VoiceoverMixer {
public:
	struct Take {
		QString path;          // WAV on disk (any rate/channels; resampled)
		qint64 outStartMs = 0; // placement on the output timeline
		qint64 srcStartMs = 0; // offset into the source (trim/split)
		qint64 playMs = 0;     // played length (0 = to end of source)
		double volume = 1.0;   // linear gain
		int fadeInMs = 15;
		int fadeOutMs = 15;
		// Shape of those fades. Straight lines unless the clip says otherwise.
		FadeCurve fadeInCurve = FadeCurve::Linear;
		FadeCurve fadeOutCurve = FadeCurve::Linear;
		// Keeps a session-cached decoded file alive until every mix using this
		// take has finished. Eviction must not delete another worker's input.
		std::shared_ptr<const void> sourceLease;
	};

	// Mix `takes` over `videoPath`'s audio, replacing `videoPath` in place.
	// originalVolume scales the source audio (0..2); when duck is true the source
	// dips under narration. Returns "" on success, else an error message. Honors
	// *cancel if provided.
	// A nonnegative maxOutputMs bounds the mixed audio while retaining each
	// take's original fade envelope; -1 keeps the normal narration behavior.
	static QString mix(const QString &videoPath, double originalVolume, bool duck,
			   const std::vector<Take> &takes, std::atomic<bool> *cancel,
			   qint64 maxOutputMs = -1);

	// Decode and place `takes` into one interleaved stereo 48 kHz float buffer,
	// with no base track under them. Same placement, gain and fade rules mix()
	// uses, so what the preview plays is what the export renders. Returns an
	// empty buffer if nothing decodes or *cancel is set.
	// maxOutputMs optionally fixes the output duration, including trailing silence.
	static std::vector<float> renderTakes(const std::vector<Take> &takes,
					      std::atomic<bool> *cancel = nullptr,
					      qint64 maxOutputMs = -1);

	// Decode any audio file to a 16-bit PCM WAV (48 kHz stereo) at `outWav`, so an
	// imported track becomes a normal voiceover take (waveform + trim + mix all
	// work uniformly). `speed` > 1 shortens the result (pitch preserved via
	// atempo), matching a clip played faster. Returns true on success.
	static bool decodeToWav(const QString &inPath, const QString &outWav, double speed = 1.0);

#ifdef HARPIA_HAVE_XA1
	// Deliver stereo float blocks at 48 kHz from an already opened media input.
	// Returning false from the callback stops decoding.
	static void decodePreview(AVIOContext &input, qint64 maxMs,
				  const std::function<bool(const float *, size_t)> &consume);
#endif

	// Exposed for unit testing: apply gain + shaped fades to one take and add it
	// into `mix` (interleaved stereo) at `startFrame`; and build the ducking gain
	// envelope. Pure math, no libav.
	static void addTake(std::vector<float> &mix, const std::vector<float> &take,
			    long long startFrame, double volume, int fadeInFrames,
			    int fadeOutFrames, FadeCurve inCurve = FadeCurve::Linear,
			    FadeCurve outCurve = FadeCurve::Linear,
			    long long envelopeFrames = -1);
	static std::vector<float> duckEnvelope(long long totalFrames,
					       const std::vector<std::pair<long long, long long>> &spans,
					       float duckLevel, int attackFrames, int releaseFrames);
};

} // namespace harpia
