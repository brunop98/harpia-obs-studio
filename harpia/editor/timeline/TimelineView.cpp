#include "TimelineView.hpp"
#include "PastePlacement.hpp"

#include "SoundRules.hpp"
#include "SceneSplit.hpp"
#include "SeparateClips.hpp"
#include "TextVariations.hpp"

#include "editor/Filmstrip.hpp"
#include "ClipVariations.hpp"

#include "../MediaFiles.hpp"

#include "../component/BuiltinComponents.hpp"
#include "../component/ComponentRegistry.hpp"

#include "../../ui/SearchPicker.hpp"
#include "../../ui/UiIcons.hpp"
#include "../../ui/UiText.hpp"
#include "../../ui/ColorField.hpp"
#include "../../ui/MenuHints.hpp"
#include "../TimeText.hpp"

#include <QColorDialog>
#include <QInputDialog>
#include <QFontMetrics>
#include <QLineEdit>
#include <QKeyEvent>
#include <QHash>
#include <QMenu>
#include <QMimeData>
#include <QDragEnterEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QSet>
#include <QPixmap>
#include <QIcon>
#include <QPainterPath>
#include <QPolygonF>
#include <QToolTip>
#include <QRandomGenerator>
#include <QResizeEvent>
#include <QScrollBar>
#include <QTimer>
#include <QWheelEvent>
#include <QUuid>

#include <limits>

namespace harpia {

namespace {
// An effect clip's strip label, asking the registry for each component's
// display name. Here rather than in the model so TimelineModel keeps knowing
// nothing about the registry.
QString effectClipLabel(const TlClip &c)
{
	return c.effectLabel([](const QString &id) {
		const ComponentType *t = ComponentRegistry::instance().find(id);
		return t ? t->displayName : id;
	});
}
} // namespace

namespace {
constexpr qint64 kTailMs = 5000;   // draggable space past the end
constexpr qint64 kMinSpanMs = 8000;

struct SpeedRippleTiming {
	qint64 start = 0, duration = 0;
	double speed = 1.0;
};
using SpeedRippleSnapshot = QMap<int, QVector<SpeedRippleTiming>>;

SpeedRippleSnapshot captureSpeedRipple(const TimelineModel &model, const QVector<QPair<int, int>> &which)
{
	SpeedRippleSnapshot snapshot;
	for (const auto &p : which) {
		if (p.first < 0 || p.first >= model.tracks.size() || snapshot.contains(p.first))
			continue;
		const TlTrack &track = model.tracks[p.first];
		if (!track.rippleSpeed || track.locked || p.second < 0 || p.second >= track.clips.size())
			continue;
		QVector<SpeedRippleTiming> timings;
		timings.reserve(track.clips.size());
		for (const TlClip &clip : track.clips)
			timings.push_back({clip.outStartMs, clip.outDurationMs(), clip.speed});
		snapshot.insert(p.first, std::move(timings));
	}
	return snapshot;
}

void applySpeedRipple(TimelineModel &model, const SpeedRippleSnapshot &snapshot)
{
	for (auto it = snapshot.constBegin(); it != snapshot.constEnd(); ++it) {
		TlTrack &track = model.tracks[it.key()];
		const auto &before = it.value();
		if (track.locked || !track.rippleSpeed || track.clips.size() != before.size())
			continue;
		QSet<qint64> changedStarts;
		for (int i = 0; i < before.size(); ++i) {
			const TlClip &clip = track.clips[i];
			if (clip.speed != before[i].speed)
				changedStarts.insert(before[i].start);
		}
		if (changedStarts.isEmpty())
			continue; // a normal trim or position edit never ripples
		// Clips beginning together share one outgoing edge. Its movement is
		// the duration change of their whole envelope, not the sum of each
		// member's changes: an unchanged longer clip still holds that edge.
		QMap<qint64, QPair<qint64, qint64>> cohorts;
		for (int i = 0; i < before.size(); ++i) {
			if (!changedStarts.contains(before[i].start))
				continue;
			auto &envelope = cohorts[before[i].start];
			envelope.first = std::max(envelope.first, before[i].duration);
			envelope.second = std::max(envelope.second, track.clips[i].outDurationMs());
		}
		QVector<QPair<qint64, qint64>> changes;
		for (auto cohort = cohorts.constBegin(); cohort != cohorts.constEnd(); ++cohort) {
			const qint64 delta = cohort.value().second - cohort.value().first;
			if (delta != 0)
				changes.push_back({cohort.key(), delta});
		}
		if (changes.isEmpty())
			continue;
		QVector<qint64> prefix(changes.size() + 1, 0);
		for (int i = 0; i < changes.size(); ++i)
			prefix[i + 1] = prefix[i] + changes[i].second;
		// Work from the unchanged timing snapshot, not the starts shifted by
		// an earlier selected clip. Each recipient moves once by the total
		// duration delta before it, without sorting/replacing the clip vector.
		for (int i = 0; i < before.size(); ++i) {
			const auto at = std::lower_bound(changes.constBegin(), changes.constEnd(), before[i].start,
				[](const QPair<qint64, qint64> &change, qint64 start) { return change.first < start; });
			const qint64 shift = prefix[at - changes.constBegin()];
			if (shift != 0)
				track.clips[i].outStartMs = std::max<qint64>(0, track.clips[i].outStartMs + shift);
		}
	}
}

// Colours all live in EditorColors (cl_), edited live from the Developer Panel.
} // namespace

TimelineView::TimelineView(QWidget *parent) : QWidget(parent)
{
	// Connect first: preview, Inspector, saves and undo must all see the
	// propagated pool rather than one changed member and several stale copies.
	connect(this, &TimelineView::clipsChanged, this, [this]() {
		const TlClip *selected = selectedClipPtr();
		const QString error = instances_.sync(
			model_, [this](int id) { return sourceDurationMs(id); }, selected ? selected->objectId : 0);
		if (!error.isEmpty()) {
			emit instanceEditRejected(error);
		}
	});
	setFocusPolicy(Qt::ClickFocus);
	setMouseTracking(true);
	// Drop a video or an image straight onto the lanes.
	setAcceptDrops(true);
	setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
	setToolTip(QStringLiteral("Drag clips to move · Drag an edge to trim · Right-click to split\n"
				  "Double-click above the time ruler to add a marker\n"
				  "Right-click the ruler for markers and video end\n"
				  "Scroll to zoom · Middle-drag or Shift+scroll to pan\n"
				  "Alt+scroll to move the lanes"));
	setAccessibleDescription(QStringLiteral("Timeline. Add markers by double-clicking the upper ruler, "
					       "or right-click the ruler to add markers and set the video end."));
	anim_ = new QTimer(this);
	anim_->setInterval(16);
	connect(anim_, &QTimer::timeout, this, &TimelineView::animateStep);

	// Shown only when the lanes are taller than the view; see syncLaneBar.
	laneBar_ = new QScrollBar(Qt::Vertical, this);
	laneBar_->setCursor(Qt::ArrowCursor);
	laneBar_->setToolTip(QStringLiteral("More lanes below. Alt+scroll over the lanes moves them too."));
	laneBar_->setStyleSheet(QStringLiteral(
		"QScrollBar:vertical{background:transparent;width:10px;margin:0;}"
		"QScrollBar::handle:vertical{background:rgba(255,255,255,70);border-radius:4px;min-height:24px;}"
		"QScrollBar::handle:vertical:hover{background:rgba(255,255,255,110);}"
		"QScrollBar::add-line:vertical,QScrollBar::sub-line:vertical{height:0;}"
		"QScrollBar::add-page:vertical,QScrollBar::sub-page:vertical{background:transparent;}"));
	laneBar_->hide();
	connect(laneBar_, &QScrollBar::valueChanged, this, [this](int v) {
		if (v != laneScroll_) {
			laneScroll_ = v;
			update();
		}
	});
}

void TimelineView::animateStep()
{
	auto easeI = [](qint64 &cur, qint64 tgt) -> bool {
		if (cur == tgt)
			return false;
		qint64 step = qint64((tgt - cur) * 0.25);
		if (step == 0)
			step = (tgt > cur) ? 1 : -1;
		cur += step;
		if ((tgt > cur) != (step > 0))
			cur = tgt;
		return true;
	};
	auto easeZ = [](double &cur, double tgt) -> bool {
		if (std::abs(cur - tgt) < 1e-4)
			return false;
		cur += (tgt - cur) * 0.25;
		if (std::abs(cur - tgt) / std::max(1.0, tgt) < 1e-3)
			cur = tgt;
		return true;
	};
	bool moving = false;
	if (easeZ(zoom_, zoomTarget_)) {
		viewStart_ = zoomAnchorMs_ - qint64(zoomAnchorFrac_ * visibleMs());
		clampView();
		viewTarget_ = viewStart_;
		moving = true;
	} else if (easeI(viewStart_, viewTarget_)) {
		moving = true;
	}
	update();
	if (moving)
		notifyView(); // a zoom or scroll in progress IS the interaction
	else
		anim_->stop();
}

// One place that knows what "where I am" means here, so every caller is a
// single line and none of them can disagree about it.
void TimelineView::setViewStart(qint64 startMs)
{
	viewStart_ = startMs;
	clampView();
	// The ease targets have to follow, or the next animation frame would drag
	// the view back to wherever the last wheel gesture was heading.
	viewTarget_ = viewStart_;
	zoomTarget_ = zoom_;
	update();
	notifyView();
}

void TimelineView::notifyView()
{
	emit viewChanged(spanMs(), viewStart_, visibleMs(), playheadMs_);
}

void TimelineView::setModelQuiet(const TimelineModel &m)
{
	// A relayout only when the lanes changed: the live voiceover take calls
	// this ten times a second with nothing but a longer clip.
	bool lanesChanged = m.tracks.size() != model_.tracks.size();
	for (int i = 0; !lanesChanged && i < m.tracks.size(); ++i)
		lanesChanged = m.tracks[i].kind != model_.tracks[i].kind;
	model_ = m;
	instances_.reset(model_);
	if (selHeaderTrack_ >= model_.tracks.size())
		selHeaderTrack_ = -1;
	auto valid = [this](int t, int c) {
		return t >= 0 && t < model_.tracks.size() && c >= 0 && c < model_.tracks[t].clips.size();
	};
	if (!valid(selTrack_, selClip_)) {
		selTrack_ = selClip_ = -1;
		selTransition_ = false;
	}
	for (auto it = extraSel_.begin(); it != extraSel_.end();)
		it = valid(it->first, it->second) ? std::next(it) : extraSel_.erase(it);
	if (hoverTrTrack_ >= 0 && !valid(hoverTrTrack_, hoverTrClip_))
		hoverTrTrack_ = hoverTrClip_ = -1;
	clampView();
	update();
	if (lanesChanged)
		updateGeometry();
}

void TimelineView::setModelAndCommit(const TimelineModel &m)
{
	TimelineModel next = m;
	const QString error = instances_.sync(next, [this](int id) { return sourceDurationMs(id); });
	setModelQuiet(next);
	if (!error.isEmpty()) {
		emit instanceEditRejected(error);
	}
	commitEdit();
}

void TimelineView::editModel(const std::function<void(TimelineModel &)> &fn)
{
	if (!fn)
		return;
	fn(model_);
	update();
	commitEdit();
}

int TimelineView::editLaneCaptions(int track, const std::function<void(TlClip &)> &fn)
{
	if (!fn || track < 0 || track >= model_.tracks.size() || model_.tracks[track].locked)
		return 0;
	int n = 0;
	for (TlClip &c : model_.tracks[track].clips) {
		if (c.type != TlClip::Type::Text)
			continue;
		fn(c);
		++n;
	}
	if (n) {
		update();
		emit clipsChanged();
	}
	return n;
}

int TimelineView::editClips(const QVector<QPair<int, int>> &which, const std::function<void(TlClip &)> &fn)
{
	if (!fn)
		return 0;
	return editClipsAt(which, [&fn](const QPair<int, int> &, TlClip &c) { fn(c); });
}

int TimelineView::editClipsAt(const QVector<QPair<int, int>> &which,
			      const std::function<void(const QPair<int, int> &, TlClip &)> &fn)
{
	if (!fn)
		return 0;
	const SpeedRippleSnapshot before = captureSpeedRipple(model_, which);
	int n = 0;
	for (const auto &p : which) {
		if (p.first < 0 || p.first >= model_.tracks.size() || model_.tracks[p.first].locked || p.second < 0 ||
		    p.second >= model_.tracks[p.first].clips.size())
			continue;
		fn(p, model_.tracks[p.first].clips[p.second]);
		++n;
	}
	if (n) {
		applySpeedRipple(model_, before);
		syncTransitionDefaults(true);
		update();
		emit clipsChanged();
	}
	return n;
}

int TimelineView::laneCaptionCount(int track) const
{
	if (track < 0 || track >= model_.tracks.size())
		return 0;
	int n = 0;
	for (const TlClip &c : model_.tracks[track].clips)
		n += c.type == TlClip::Type::Text;
	return n;
}

void TimelineView::editSoundRules(const std::function<void(QVector<TlSoundRule> &)> &fn)
{
	if (!fn)
		return;
	fn(model_.soundRules);
	update();
	commitEdit();
}

void TimelineView::setModel(const TimelineModel &m)
{
	cancelMarkerDrag();
	selectedMarkerMs_ = -1;
	selectedEndMarker_ = false;
	model_ = m;
	syncTransitionDefaults(false);
	instances_.reset(model_);
	selHeaderTrack_ = -1;
	selTrack_ = selClip_ = -1;
	// The extras are indices into the OLD model; a new one makes them meaningless
	// and possibly out of range. Clearing the primary without them was how undo
	// came back holding a selection that pointed past the end of a track.
	extraSel_.clear();
	selTransition_ = false;
	hoverTrTrack_ = hoverTrClip_ = -1;
	clampView();
	update();
	updateGeometry();
}

// ---- Slip ---------------------------------------------------------------------

qint64 TimelineView::slipSourceMs(const TlClip &c) const
{
	return srcThumbDur_.value(c.sourceId, 0);
}

bool TimelineView::canSlip(int track, int clip, QString *why) const
{
	const auto no = [why](const QString &reason) {
		if (why)
			*why = reason;
		return false;
	};
	if (track < 0 || track >= model_.tracks.size() || clip < 0 || clip >= model_.tracks[track].clips.size())
		return no(QString());
	const TlTrack &t = model_.tracks[track];
	const TlClip &c = t.clips[clip];
	if (t.locked)
		return no(QStringLiteral("This lane is locked, so its clips cannot change. Right-click the lane "
					 "header and choose Unlock track."));
	if (c.freeDuration())
		return no(QStringLiteral("Only video and audio clips have footage to slip through."));
	if (c.soundRule != 0)
		return no(QStringLiteral("A sound rule places this sound. Choose Convert to normal clips on the "
					 "Sounds lane to make it yours first."));
	if (!c.tts.isEmpty())
		return no(QStringLiteral("A narration's captions are timed to its words: slipping the speech "
					 "would leave them saying something else. Re-speak or trim it instead."));
	const qint64 total = slipSourceMs(c);
	if (c.srcStartMs <= 0 && (total <= 0 || c.srcEndMs >= total))
		return no(QStringLiteral("This clip already shows all of its footage: there is nothing before or "
					 "after it to slip to. Trim it shorter first."));
	if (why)
		why->clear();
	return true;
}

QVector<QPair<int, int>> TimelineView::slipPartners(int track, int clip) const
{
	QVector<QPair<int, int>> out;
	if (track < 0 || track >= model_.tracks.size() || clip < 0 || clip >= model_.tracks[track].clips.size())
		return out;
	const TlClip &c = model_.tracks[track].clips[clip];
	if (c.link == 0)
		return out;
	for (const auto &lp : model_.linkedClips(c.link)) {
		if (lp == qMakePair(track, clip) || model_.tracks[lp.first].locked)
			continue;
		const TlClip &o = model_.tracks[lp.first].clips[lp.second];
		if (o.type == TlClip::Type::Video && o.sourceId == c.sourceId)
			out.append(lp);
	}
	return out;
}

void TimelineView::slipRange(int track, int clip, qint64 *lo, qint64 *hi) const
{
	*lo = *hi = 0;
	if (track < 0 || track >= model_.tracks.size() || clip < 0 || clip >= model_.tracks[track].clips.size())
		return;
	// Every one of them has to stay inside its footage: the tightest of their
	// limits is the slip's.
	qint64 l = std::numeric_limits<qint64>::min() / 4;
	qint64 h = std::numeric_limits<qint64>::max() / 4;
	const auto limitBy = [this, &l, &h](const TlClip &o) {
		const qint64 total = slipSourceMs(o);
		l = std::max(l, tlSlipFit(o.srcStartMs, o.srcEndMs, total, l));
		h = std::min(h, tlSlipFit(o.srcStartMs, o.srcEndMs, total, h));
	};
	limitBy(model_.tracks[track].clips[clip]);
	for (const auto &lp : slipPartners(track, clip))
		limitBy(model_.tracks[lp.first].clips[lp.second]);
	*lo = std::min<qint64>(0, l);
	*hi = std::max<qint64>(0, h);
}

qint64 TimelineView::applySlip(int track, int clip, qint64 deltaMs)
{
	if (!canSlip(track, clip))
		return 0;
	qint64 lo = 0, hi = 0;
	slipRange(track, clip, &lo, &hi);
	const qint64 d = std::clamp(deltaMs, lo, hi);
	if (d == 0)
		return 0;
	// Only the source window moves -- place, length, neighbours, keys and
	// fades all stay as they were; its detached sound moves with it, so
	// picture and sound stay together.
	QVector<QPair<int, int>> all = slipPartners(track, clip);
	all.prepend(qMakePair(track, clip));
	for (const auto &lp : all) {
		TlClip &o = model_.tracks[lp.first].clips[lp.second];
		o.srcStartMs += d;
		o.srcEndMs += d;
	}
	update();
	commitEdit(); // one undo step
	const TlClip &c = model_.tracks[track].clips[clip];
	const bool over = playheadMs_ >= c.outStartMs && playheadMs_ < c.outEndMs();
	emitScrubAt(over ? playheadMs_ : c.outStartMs);
	return d;
}

void TimelineView::setSourceThumbs(int sourceId, const QVector<QImage> &thumbs, qint64 durationMs)
{
	srcThumbs_[sourceId] = thumbs;
	srcThumbDur_[sourceId] = durationMs;
	double aspect = 16.0 / 9.0;
	for (const QImage &t : thumbs)
		if (!t.isNull()) {
			aspect = double(t.width()) / double(t.height());
			break;
		}
	srcAspect_[sourceId] = aspect;
	// New thumbs invalidate the scaled-pixmap cache built from the old ones.
	stripPix_.remove(sourceId);
	stripPixSize_.remove(sourceId);
	update();
}

const QVector<QPixmap> &TimelineView::scaledStrip(int sourceId, const QVector<QImage> &strip, int tileW,
						  int th) const
{
	// Rebuilt only when the thumbs changed (handled in setSourceThumbs) or the
	// tile geometry did (lane height / aspect) -- zooming the timeline does
	// NOT change tile size, so scrub and playback repaints always hit.
	auto szIt = stripPixSize_.constFind(sourceId);
	auto pxIt = stripPix_.find(sourceId);
	if (szIt == stripPixSize_.constEnd() || szIt.value() != qMakePair(tileW, th) ||
	    pxIt == stripPix_.end() || pxIt.value().size() != strip.size()) {
		QVector<QPixmap> v;
		v.reserve(strip.size());
		for (const QImage &im : strip)
			v.append(im.isNull() ? QPixmap()
					     : QPixmap::fromImage(im.scaled(
						       tileW, th, Qt::IgnoreAspectRatio,
						       Qt::SmoothTransformation)));
		pxIt = stripPix_.insert(sourceId, v);
		stripPixSize_.insert(sourceId, qMakePair(tileW, th));
	}
	return pxIt.value();
}

QColor TimelineView::randomPastel()
{
	// Random hue, gentle saturation: distinct but never garish, and dark enough
	// that white clip text stays readable.
	const int hue = QRandomGenerator::global()->bounded(360);
	return QColor::fromHsv(hue, 90, 150);
}

void TimelineView::renumberTracks()
{
	// Video lanes are numbered bottom-up (V1 is the bottom/background layer,
	// matching the convention that a higher lane renders in front); audio
	// top-down.
	//
	// Only the automatic names are rewritten. This runs after every change to
	// the track list, and it used to rewrite every name -- so "Narration"
	// became "A2" again the moment any other lane was added or removed. A name
	// the user typed is theirs; the counters still advance past it so that the
	// automatic names around it stay in order.
	const int nv = model_.videoTrackCount();
	int a = 0, e = 0, v = 0;
	for (int i = 0; i < model_.tracks.size(); ++i) {
		TlTrack &t = model_.tracks[i];
		QString auto_;
		switch (t.kind) {
		case TlTrack::Kind::Video:
			// Numbered bottom-up, so V1 is the lowest picture track.
			auto_ = QStringLiteral("V%1").arg(nv - v++);
			break;
		case TlTrack::Kind::Effect:
			auto_ = QStringLiteral("FX%1").arg(++e);
			break;
		case TlTrack::Kind::Audio:
			auto_ = QStringLiteral("A%1").arg(++a);
			break;
		}
		if (TlTrack::isAutoName(t.name))
			t.name = auto_;
	}
}

void TimelineView::addTrack(TlTrack::Kind kind, int atIndex)
{
	const int np = model_.pictureTrackCount();
	// Picture tracks (video + effect) live above audio tracks; clamp the
	// insertion into that group. An effect track is a picture track: it has to
	// be able to sit between two video tracks, because where it sits is what
	// decides what it grades.
	const int lo = TimelineModel::isPictureKind(kind) ? 0 : np;
	const int hi = TimelineModel::isPictureKind(kind) ? np : model_.tracks.size();
	int at = (atIndex < 0) ? lo : std::clamp(atIndex, lo, hi);

	TlTrack t;
	t.kind = kind;
	t.color = randomPastel();
	model_.tracks.insert(at, t);
	if (selTrack_ >= at)
		++selTrack_;
	renumberTracks();
	updateGeometry();
	update();
	commitEdit();
}

void TimelineView::renameTrack(int index, const QString &name)
{
	if (index < 0 || index >= model_.tracks.size())
		return;
	TlTrack &t = model_.tracks[index];
	t.autoLane = false; // named, so it is the user's lane now
	// An empty name would leave the header blank with no way back, so it
	// falls back to the automatic V1/A1 numbering -- as does typing one of
	// those names yourself, which renumbering will then keep in step.
	t.name = name.trimmed();
	renumberTracks();
	update();
	commitEdit();
}

qint64 TimelineView::mediaEndMs(int exceptTrack, int exceptClip) const
{
	// Media first: a video or audio clip with a source behind it. When the
	// timeline has none (a slideshow of stills and captions), the last clip of
	// any kind is the end -- "the whole timeline" still means something.
	qint64 media = 0, any = 0;
	for (int t = 0; t < model_.tracks.size(); ++t)
		for (int c = 0; c < model_.tracks[t].clips.size(); ++c) {
			if (t == exceptTrack && c == exceptClip)
				continue;
			const TlClip &k = model_.tracks[t].clips[c];
			any = std::max(any, k.outEndMs());
			if (k.type == TlClip::Type::Video && k.sourceId > 0)
				media = std::max(media, k.outEndMs());
		}
	return media > 0 ? media : any;
}

bool TimelineView::fitClipToTimeline(int track, int clip)
{
	if (track < 0 || track >= model_.tracks.size())
		return false;
	TlTrack &t = model_.tracks[track];
	if (t.locked || clip < 0 || clip >= t.clips.size())
		return false;
	const qint64 end = mediaEndMs(track, clip);
	if (end <= 0)
		return false;
	TlClip &c = t.clips[clip];
	// Fit is an explicit layout command: it targets the existing timeline
	// end. Moving other clips when its speed changes would move that target
	// away again, so this operation deliberately bypasses speed ripple.
	c.outStartMs = 0;
	if (c.freeDuration()) {
		// A caption, still or effect has no clock of its own: its length IS
		// its source range.
		c.srcStartMs = 0;
		c.srcEndMs = end;
	} else {
		// A media clip keeps its source range and is re-timed to fit: the
		// speed that makes its footage last exactly the timeline. Clamped to
		// what the speed control allows, so a ten-second clip is not asked
		// to fill an hour at a crawl nobody meant.
		const double srcLen = double(std::max<qint64>(1, c.srcLenMs()));
		c.speed = std::clamp(srcLen / double(end), 0.1, 20.0);
	}
	c.clampFades();
	update();
	commitEdit();
	return true;
}

int TimelineView::moveTrack(int from, int to)
{
	const int n = model_.tracks.size();
	if (from < 0 || from >= n)
		return -1;
	const bool picture = TimelineModel::isPictureKind(model_.tracks[from].kind);
	const int np = model_.pictureTrackCount();
	const int lo = picture ? 0 : np;
	const int hi = picture ? np : n;
	to = std::clamp(to, lo, hi);
	// "Before itself" and "after itself" are both where it already is.
	if (to == from || to == from + 1)
		return -1;
	const int ni = to > from ? to - 1 : to; // its index once `from` is gone

	// Every index the view holds onto shifts with the lanes between the two
	// positions, so the selection follows the lane rather than the slot.
	const auto remap = [from, to, ni](int i) {
		if (i < 0)
			return i;
		if (i == from)
			return ni;
		if (from < i && i < to)
			return i - 1;
		if (to <= i && i < from)
			return i + 1;
		return i;
	};
	TlTrack t = model_.tracks[from];
	t.autoLane = false; // placed by hand: the user's lane now
	model_.tracks.remove(from);
	model_.tracks.insert(ni, t);

	selTrack_ = remap(selTrack_);
	selHeaderTrack_ = remap(selHeaderTrack_);
	QSet<QPair<int, int>> extra;
	for (const auto &pr : extraSel_)
		extra.insert({remap(pr.first), pr.second});
	extraSel_ = extra;
	hoverTrTrack_ = hoverTrClip_ = -1;
	hoverSeamTrack_ = -1;

	renumberTracks(); // V1 is still the bottom video lane, whichever one that now is
	update();
	commitEdit(); // the composite and the mix both read the order
	return ni;
}

int TimelineView::trackInsertAtY(int from, int y) const
{
	const int n = model_.tracks.size();
	if (from < 0 || from >= n)
		return -1;
	const bool picture = TimelineModel::isPictureKind(model_.tracks[from].kind);
	const int np = model_.pictureTrackCount();
	const int lo = picture ? 0 : np;
	const int hi = picture ? np : n;
	// The slot before the first lane of the group whose middle is below the
	// pointer; past them all, the slot after the group's last lane.
	for (int i = lo; i < hi; ++i)
		if (y < laneRect(i).center().y())
			return i;
	return hi;
}

void TimelineView::deleteTrack(int index)
{
	if (index < 0 || index >= model_.tracks.size())
		return;
	model_.tracks.remove(index);
	if (selHeaderTrack_ == index)
		selHeaderTrack_ = -1;
	else if (selHeaderTrack_ > index)
		--selHeaderTrack_;
	if (selTrack_ == index) {
		selTrack_ = selClip_ = -1;
		selTransition_ = false;
	} else if (selTrack_ > index) {
		--selTrack_;
	}
	QSet<QPair<int, int>> remaining;
	for (const auto &p : extraSel_)
		if (p.first != index)
			remaining.insert({p.first > index ? p.first - 1 : p.first, p.second});
	extraSel_ = remaining;
	hoverTrTrack_ = hoverTrClip_ = hoverSeamTrack_ = -1;
	renumberTracks();
	clampView();
	updateGeometry();
	update();
	emit selectionChanged(selTrack_, selClip_);
	commitEdit();
}

void TimelineView::setSnapEnabled(bool on)
{
	if (snap_ == on)
		return;
	snap_ = on;
	if (!on)
		snapLineMs_ = -1; // toggled off mid-drag: drop the guide too
	update();
}

void TimelineView::zoomToFit()
{
	// The edit across the whole width, with a sliver to spare after its last
	// clip. This used to be zoom 1, the whole SPAN -- which includes the
	// draggable tail past the end and is never under kMinSpanMs -- so on a
	// short edit Fit left half the view empty, and from the default zoom it
	// changed nothing at all.
	const qint64 dur = timelineExtentMs();
	const qint64 want = dur > 0 ? dur + std::max<qint64>(200, dur / 40) : spanMs();
	zoom_ = zoomTarget_ = std::clamp(double(spanMs()) / double(want), 1.0, lp_.maxZoom);
	viewStart_ = viewTarget_ = 0;
	if (anim_)
		anim_->stop();
	notifyView();
	update();
}

void TimelineView::addClip(TlTrack::Kind kind, const TlClip &clip)
{
	// The last UNLOCKED lane of the kind. Locked means "nothing changes on this
	// lane", and a clip landing on it from a menu action is a change.
	int idx = -1;
	for (int i = model_.tracks.size() - 1; i >= 0; --i)
		if (model_.tracks[i].kind == kind && !model_.tracks[i].locked) {
			idx = i;
			break;
		}
	if (idx < 0) {
		// No lane, or every lane of the kind is locked: a new one at the bottom
		// of the kind's group. Marked automatic, so it tidies itself away again
		// if the clip is later moved off it.
		const int np = model_.pictureTrackCount();
		TlTrack t;
		t.kind = kind;
		t.color = randomPastel();
		t.autoLane = true;
		idx = TimelineModel::isPictureKind(kind) ? np : model_.tracks.size();
		model_.tracks.insert(idx, t);
		renumberTracks();
	}
	model_.tracks[idx].clips.append(clip);
	selTrack_ = idx;
	selClip_ = model_.tracks[idx].clips.size() - 1;
	clampView();
	updateGeometry();
	update();
	commitEdit();
	emit selectionChanged(selTrack_, selClip_);
}

// A caption or still added at the playhead must never cover a clip that is
// already there. Lanes of the kind are tried from the TOP down (a caption
// belongs above the footage it labels); the first unlocked one with nothing
// under the new clip's span takes it. When every lane is busy there, a new
// lane appears at the top of the group -- automatic, so it tidies itself
// away again if the clip is later moved off it.
int TimelineView::addClipOnFreeLane(TlTrack::Kind kind, const TlClip &clip)
{
	const qint64 a = clip.outStartMs;
	const qint64 b = clip.outEndMs();
	int firstOfKind = -1;
	for (int i = 0; i < model_.tracks.size(); ++i) {
		const TlTrack &t = model_.tracks[i];
		if (t.kind != kind)
			continue;
		if (firstOfKind < 0)
			firstOfKind = i;
		if (t.locked)
			continue;
		bool busy = false;
		for (const TlClip &k : t.clips)
			if (k.outStartMs < b && k.outEndMs() > a) {
				busy = true;
				break;
			}
		if (!busy) {
			model_.tracks[i].clips.append(clip);
			selTrack_ = i;
			selClip_ = model_.tracks[i].clips.size() - 1;
			clampView();
			updateGeometry();
			update();
			commitEdit();
			emit selectionChanged(selTrack_, selClip_);
			return i;
		}
	}
	int at = firstOfKind;
	if (at < 0)
		at = TimelineModel::isPictureKind(kind) ? 0 : model_.tracks.size();
	return addClipAt(kind, clip, -1, at);
}

// addClip() appends to the LAST lane of a kind, which is fine for a menu action
// but wrong for a drop: the pointer was over a particular lane, or between two
// of them. This takes the answer dropTargetAt() already worked out.
int TimelineView::placePasted(const QVector<QPair<TlTrack::Kind, QVector<TlClip>>> &groups)
{
	// Pictures first: a new picture lane goes in above the audio group, so
	// placing it later would shift the audio lane just chosen.
	QVector<QPair<TlTrack::Kind, QVector<TlClip>>> ordered;
	for (const auto &g : groups)
		if (TimelineModel::isPictureKind(g.first) && !g.second.isEmpty())
			ordered.append(g);
	for (const auto &g : groups)
		if (!TimelineModel::isPictureKind(g.first) && !g.second.isEmpty())
			ordered.append(g);
	if (ordered.isEmpty())
		return -1;
	int firstLane = -1, firstClip = -1;
	for (const auto &g : ordered) {
		const int before = model_.tracks.size();
		const int lane = paste_placement::place(model_, g.first, g.second, randomPastel());
		if (firstLane < 0) {
			firstLane = lane;
			firstClip = model_.tracks[lane].clips.size() - g.second.size();
		} else if (model_.tracks.size() > before && lane <= firstLane) {
			++firstLane; // a lane made above the first one moved it down
		}
	}
	renumberTracks();
	selTrack_ = firstLane;
	selClip_ = firstClip;
	extraSel_.clear();
	selTransition_ = false;
	clampView();
	updateGeometry();
	update();
	commitEdit();
	emit selectionChanged(selTrack_, selClip_);
	return firstLane;
}

int TimelineView::addClipAt(TlTrack::Kind kind, const TlClip &clip, int track, int newTrackAt)
{
	int target = -1;
	if (newTrackAt >= 0) {
		TlTrack t;
		t.kind = kind;
		t.color = randomPastel();
		t.autoLane = true; // made by the drop, unmade when the clip leaves
		target = std::clamp(newTrackAt, 0, int(model_.tracks.size()));
		model_.tracks.insert(target, t);
		renumberTracks();
	} else if (track >= 0 && track < model_.tracks.size() &&
		   model_.tracks[track].kind == kind && !model_.tracks[track].locked) {
		target = track;
	}
	if (target < 0) {
		// Nowhere sensible was named -- a locked lane, or one of the wrong kind.
		// Falling back to addClip is better than dropping the file on the floor:
		// something appears, and it appears somewhere the user can see and move.
		addClip(kind, clip);
		return selTrack_;
	}
	model_.tracks[target].clips.append(clip);
	selTrack_ = target;
	selClip_ = model_.tracks[target].clips.size() - 1;
	clampView();
	updateGeometry();
	update();
	commitEdit();
	emit selectionChanged(selTrack_, selClip_);
	return target;
}

bool TimelineView::copySelectedTrack(TlTrack *out) const
{
	if (!out || selHeaderTrack_ < 0 || selHeaderTrack_ >= model_.tracks.size())
		return false;
	*out = model_.tracks[selHeaderTrack_]; // clips and all -- a track IS its clips
	return true;
}

// `name` with the smallest trailing number that no lane is using: "Narration"
// -> "Narration 2", and a copy of "Narration 2" -> "Narration 3" rather than
// "Narration 2 2", since a trailing number is read as the count and replaced.
QString TimelineView::uniqueTrackName(const QString &name) const
{
	QString base = name.trimmed();
	// Strip " <digits>" off the end, if that is how the name ends.
	int i = base.size();
	while (i > 0 && base.at(i - 1).isDigit())
		--i;
	if (i > 0 && i < base.size() && base.at(i - 1) == QLatin1Char(' '))
		base = base.left(i - 1);
	const auto taken = [this](const QString &n) {
		for (const TlTrack &t : model_.tracks)
			if (t.name == n)
				return true;
		return false;
	};
	for (int n = 2;; ++n) {
		const QString cand = QStringLiteral("%1 %2").arg(base).arg(n);
		if (!taken(cand))
			return cand;
	}
}

int TimelineView::pasteTrack(const TlTrack &t, int above)
{
	TlTrack copy = t;
	QHash<int, int> groups, links;
	int nextGroup = model_.nextGroupId(), nextLink = model_.nextLinkId();
	for (TlClip &c : copy.clips) {
		c.objectId = TlClip::nextObjectId();
		c.randomClipFamily.clear();
		if (c.group) {
			if (!groups.contains(c.group)) groups.insert(c.group, nextGroup++);
			c.group = groups.value(c.group);
		}
		if (c.link) {
			if (!links.contains(c.link)) links.insert(c.link, nextLink++);
			c.link = links.value(c.link);
		}
	}
	// A fresh colour, so the duplicate is telling apart from its original at a
	// glance. An automatic NAME is left to renumberTracks below for the same
	// reason: two lanes both called V1 is how you lose track of which one you
	// just made. A typed name is kept, with a number -- "Narration 2" -- since a
	// copy of a lane you named is still that lane, and a duplicate that came
	// back as "A3" would have lost the one thing that said what was on it.
	copy.color = randomPastel();
	copy.name = TlTrack::isAutoName(copy.name) ? QString() : uniqueTrackName(copy.name);
	copy.autoLane = false;

	// Clamp into the kind's own group. Picture tracks occupy [0, np) and audio
	// [np, n): dropping a video lane in among the audio ones would break the
	// ordering the compositor and the mixer both read.
	const int np = model_.pictureTrackCount();
	const bool picture = TimelineModel::isPictureKind(copy.kind);
	const int lo = picture ? 0 : np;
	const int hi = picture ? np : int(model_.tracks.size());
	// "Above" is a smaller index: index 0 is the TOP lane.
	const int at = std::clamp(above >= 0 ? above : lo, lo, hi);

	model_.tracks.insert(at, copy);
	renumberTracks();
	// Select the new lane's header, not a clip: you just asked for a track, so
	// the thing now selected is a track -- and a second Ctrl+V stacks another
	// copy above this one rather than re-pasting onto the original.
	selHeaderTrack_ = at;
	selTrack_ = selClip_ = -1;
	selTransition_ = false;
	extraSel_.clear();
	clampView();
	updateGeometry();
	update();
	commitEdit();
	emit selectionChanged(-1, -1);
	return at;
}

// True when every file in the drag is audio-only, so the whole drag belongs on
// an audio lane. A mixed drag (a video and its music) is a picture drag: the
// audio in it finds its own lane once the window unpacks it.
bool TimelineView::allAudio(const QStringList &files)
{
	if (files.isEmpty())
		return false;
	for (const QString &f : files)
		if (!isAudioFile(f))
			return false;
	return true;
}

// Is this press a grab-to-pan? Middle button anywhere, or Alt+left for the
// mice and trackpads that have no middle button.
bool TimelineView::canPanFrom(const QMouseEvent *e)
{
	if (e->button() == Qt::MiddleButton)
		return true;
	return e->button() == Qt::LeftButton && (e->modifiers() & Qt::AltModifier);
}

QStringList TimelineView::droppableFiles(const QMimeData *mime)
{
	QStringList out;
	if (!mime || !mime->hasUrls())
		return out;
	for (const QUrl &u : mime->urls()) {
		const QString f = u.toLocalFile();
		if (!f.isEmpty() && isMediaFile(f))
			out << f;
	}
	return out;
}

void TimelineView::dragEnterEvent(QDragEnterEvent *e)
{
	bool accepted = !droppableFiles(e->mimeData()).isEmpty();
#ifdef HARPIA_HAVE_XA1
	accepted = accepted || dynamic_cast<const AudioLibRemoteServerSoundDrag *>(e->mimeData());
#endif
	if (!accepted)
		return;
	fileDrag_ = true;
	e->acceptProposedAction();
}

void TimelineView::dragMoveEvent(QDragMoveEvent *e)
{
	if (!fileDrag_)
		return;
	// An all-audio drag targets the AUDIO group, everything else the picture
	// group -- the same call an internal drag makes, so the indicator means the
	// same thing. Pointing a music file at a video lane and highlighting it
	// would have promised a landing place the drop cannot honour.
	bool audio = allAudio(droppableFiles(e->mimeData()));
#ifdef HARPIA_HAVE_XA1
	audio = audio || dynamic_cast<const AudioLibRemoteServerSoundDrag *>(e->mimeData());
#endif
	drop_ = dropTargetAt(int(e->position().y()), audio ? TlTrack::Kind::Audio : TlTrack::Kind::Video);
	update();
	e->acceptProposedAction();
}

void TimelineView::dragLeaveEvent(QDragLeaveEvent *)
{
	fileDrag_ = false;
	drop_ = DropTarget();
	update();
}

void TimelineView::dropEvent(QDropEvent *e)
{
	fileDrag_ = false;
	const DropTarget d = drop_;
	drop_ = DropTarget();
	update();
	// Where along the timeline it was dropped, not the playhead: the pointer is
	// the whole point of dropping onto the lanes rather than pressing Add.
	const qint64 at = std::max<qint64>(0, xToMs(int(e->position().x())));
#ifdef HARPIA_HAVE_XA1
	if (const auto *remoteSound = dynamic_cast<const AudioLibRemoteServerSoundDrag *>(e->mimeData())) {
		const DropTarget target = dropTargetAt(int(e->position().y()), TlTrack::Kind::Audio);
		e->acceptProposedAction();
		emit remoteAudioDropped(remoteSound->sound, target.track, target.newTrackAt, at);
		return;
	}
#endif
	const QStringList files = droppableFiles(e->mimeData());
	if (files.isEmpty())
		return;
	e->acceptProposedAction();
	emit filesDropped(files, d.track, d.newTrackAt, at);
}

const TlClip *TimelineView::selectedClipPtr() const
{
	if (selTrack_ < 0 || selTrack_ >= model_.tracks.size())
		return nullptr;
	const TlTrack &t = model_.tracks[selTrack_];
	if (selClip_ < 0 || selClip_ >= t.clips.size())
		return nullptr;
	return &t.clips[selClip_];
}

void TimelineView::updateSelectedClip(const TlClip &c)
{
	editClips({{selTrack_, selClip_}}, [&c](TlClip &clip) { clip = c; });
}

// One finished, discrete edit. Emitting the extra signal is what tells the
// window to write an undo entry NOW rather than 350ms from now: two drags in
// quick succession are two actions, and coalescing them into one entry is how
// "undo does nothing" happens (a drag out and back cancels to no change at all).
// The continuous streams -- an Inspector spin box, a held arrow key -- keep
// using plain clipsChanged() so they still coalesce.
void TimelineView::commitEdit()
{
	// Adding/pasting a clip selects it too: a previously selected header must
	// not remain armed for a later Delete or Copy after that edit.
	if (hasSelection())
		selHeaderTrack_ = -1;
	syncTransitionDefaults(true);
	emit clipsChanged();
	emit editCommitted();
}

void TimelineView::syncTransitionDefaults(bool applyToNewOverlaps)
{
	const auto &style = model_.defaults.transition;
	if (!style || *style == TlTransition{}) {
		incomingOverlaps_.clear();
		return;
	}
	QSet<quint64> current;
	for (TlTrack &track : model_.tracks) {
		if (track.kind != TlTrack::Kind::Video || track.clips.size() < 2)
			continue;
		const auto overlaps = track.overlapsBefore();
		for (int i = 0; i < overlaps.size(); ++i) {
			if (overlaps[i] <= 0)
				continue;
			TlClip &clip = track.clips[i];
			current.insert(clip.objectId);
			if (applyToNewOverlaps && !track.locked && !incomingOverlaps_.contains(clip.objectId) &&
			    clip.transition == TlTransition{})
				clip.transition = *style;
		}
	}
	incomingOverlaps_.swap(current);
}

void TimelineView::setPlayhead(qint64 outMs)
{
	// Called 30 times a second during playback. A bare update() repainted the
	// ENTIRE widget -- every lane, every filmstrip tile rescale, every
	// waveform line -- to move a 1 px marker. Repaint only the two narrow
	// bands the marker actually occupies (old spot and new), unless the
	// playhead left the visible view, in which case follow-scroll or a full
	// repaint is genuinely needed.
	const qint64 old = playheadMs_;
	playheadMs_ = outMs;
	if (old >= 0 && outMs >= 0) {
		const int x0 = msToX(old);
		const int x1 = msToX(outMs);
		if (x0 >= -8 && x0 <= width() + 8 && x1 >= -8 && x1 <= width() + 8) {
			// ±4 px covers the line, its head triangle and antialiasing.
			update(QRect(std::min(x0, x1) - 4, 0, std::abs(x1 - x0) + 9, height()));
			return;
		}
	}
	update();
}

void TimelineView::clearPlayhead()
{
	playheadMs_ = -1;
	update();
}

void TimelineView::setLayoutParams(const TimelineViewParams &p)
{
	lp_ = p;
	zoom_ = std::clamp(zoom_, 1.0, lp_.maxZoom);
	clampView();
	syncLaneBar(); // lane heights changed
	updateGeometry();
	update();
}

// ---- geometry ---------------------------------------------------------------

// The gutter can never be narrower than what it has to hold.
//
// The header's toggles are laid out at fixed offsets from its left edge, so a
// gutter set narrower than they need does not squeeze them -- it pushes the
// rightmost one out into the content area, where the clips are painted
// afterwards and cover it. The Mute toggle simply vanished under the first
// clip, which is what "the thumbnail goes over the track controls" was.
//
// Derived from the same numbers headerToggleRect uses rather than written down
// twice, so adding a fourth toggle widens the floor instead of reintroducing
// this.
int TimelineView::minGutterWidth()
{
	constexpr int kPad = 8;    // headerToggleRect's left inset
	constexpr int kSize = 16;  // a toggle
	constexpr int kGap = 4;    // between them
	constexpr int kSlots = 4;  // lock, hide, mute, solo -- the widest case (video)
	return kPad + kSlots * (kSize + kGap) - kGap + kPad;
}

int TimelineView::gutterWidth() const
{
	return std::max(lp_.gutterW, minGutterWidth());
}

QRect TimelineView::contentRect() const
{
	const int x = lp_.margin + gutterWidth();
	const int y = lp_.margin + lp_.rulerH;
	return QRect(x, y, std::max(1, width() - lp_.margin - x), std::max(1, height() - lp_.margin - y));
}

int TimelineView::laneHeight(int track) const
{
	if (track < 0 || track >= model_.tracks.size())
		return lp_.videoLaneH;
	switch (model_.tracks[track].kind) {
	case TlTrack::Kind::Video: return lp_.videoLaneH;
	case TlTrack::Kind::Effect: return lp_.effectLaneH;
	case TlTrack::Kind::Audio: break;
	}
	return lp_.audioLaneH;
}

int TimelineView::lanesHeight() const
{
	int h = 0;
	for (int i = 0; i < model_.tracks.size(); ++i)
		h += laneHeight(i) + lp_.laneGap;
	return h;
}

int TimelineView::maxLaneScroll() const
{
	return std::max(0, lanesHeight() - contentRect().height());
}

int TimelineView::laneScroll() const
{
	// Clamped on read rather than on every edit that can shorten the stack:
	// a deleted lane or a taller view simply scrolls less, from everywhere.
	return std::clamp(laneScroll_, 0, maxLaneScroll());
}

void TimelineView::setLaneScroll(int px)
{
	const int v = std::clamp(px, 0, maxLaneScroll());
	if (v == laneScroll_)
		return;
	laneScroll_ = v;
	if (laneBar_)
		laneBar_->setValue(v);
	update();
}

void TimelineView::syncLaneBar()
{
	if (!laneBar_)
		return;
	const QRect c = contentRect();
	const int max = maxLaneScroll();
	laneScroll_ = std::clamp(laneScroll_, 0, max);
	const QSignalBlocker block(laneBar_);
	laneBar_->setRange(0, max);
	laneBar_->setPageStep(c.height());
	laneBar_->setSingleStep(std::max(8, lp_.audioLaneH / 2));
	laneBar_->setValue(laneScroll_);
	laneBar_->setGeometry(width() - lp_.margin - 10, c.y(), 10, c.height());
	laneBar_->setVisible(max > 0);
}

void TimelineView::resizeEvent(QResizeEvent *e)
{
	QWidget::resizeEvent(e);
	syncLaneBar();
}

QRect TimelineView::laneRect(int track) const
{
	const QRect c = contentRect();
	int y = c.y() - laneScroll();
	for (int i = 0; i < track; ++i)
		y += laneHeight(i) + lp_.laneGap;
	return QRect(c.x(), y, c.width(), laneHeight(track));
}

QRect TimelineView::trackHeaderRect(int track) const
{
	const QRect l = laneRect(track);
	return QRect(lp_.margin, l.y(), gutterWidth(), l.height());
}

int TimelineView::laneAtY(int y) const
{
	// A lane scrolled up under the ruler is out of sight, so out of reach.
	if (y < contentRect().y())
		return -1;
	for (int i = 0; i < model_.tracks.size(); ++i) {
		const QRect l = laneRect(i);
		if (y >= l.y() && y < l.y() + l.height())
			return i;
	}
	return -1;
}

qint64 TimelineView::spanMs() const
{
	if (spanCache_ >= 0)
		return spanCache_; // held by a SpanGuard, see the header
	// Held for the length of a drag that moves or trims a clip. See
	// dragSpanMs_: without this the whole timeline rescales under the cursor,
	// continuously, for as long as you are dragging.
	if (dragSpanMs_ > 0)
		return dragSpanMs_;
	return std::max<qint64>(kMinSpanMs, timelineExtentMs() + kTailMs);
}

qint64 TimelineView::timelineExtentMs() const
{
	qint64 extent = model_.contentDurationMs();
	if (model_.hasVideoEnd())
		extent = std::max(extent, model_.videoEndMs);
	for (qint64 marker : model_.markers)
		extent = std::max(extent, marker);
	return extent;
}

qint64 TimelineView::visibleMs() const
{
	return std::max<qint64>(1, qint64(spanMs() / zoom_));
}

int TimelineView::msToX(qint64 ms) const
{
	const QRect c = contentRect();
	return c.x() + int(double(ms - viewStart_) / double(visibleMs()) * c.width());
}

qint64 TimelineView::xToMs(int x) const
{
	const QRect c = contentRect();
	if (c.width() <= 0)
		return 0;
	const double t = double(x - c.x()) / double(c.width());
	return std::clamp<qint64>(viewStart_ + qint64(std::llround(t * visibleMs())), 0, spanMs());
}

QRect TimelineView::clipRect(int track, int clip) const
{
	const TlClip &c = model_.tracks[track].clips[clip];
	const QRect l = laneRect(track);
	const int x1 = msToX(c.outStartMs);
	const int x2 = msToX(c.outEndMs());
	return QRect(x1, l.y() + 2, std::max(lp_.minClipW, x2 - x1), l.height() - 4);
}

// The drawn shape: the time span, pulled in by clipGap on each side so that two
// clips which touch show a sliver of lane between them. Never below minClipW --
// on a clip already at the floor there is nothing to give away, and a boundary
// you cannot see is still better than a clip you cannot see.
QRect TimelineView::clipPaintRect(int track, int clip) const
{
	const QRect r = clipRect(track, clip);
	const int g = std::max(0, lp_.clipGap);
	if (r.width() <= lp_.minClipW + 2 * g)
		return r;
	return r.adjusted(g, 0, -g, 0);
}

void TimelineView::clampView()
{
	viewStart_ = std::clamp<qint64>(viewStart_, 0, std::max<qint64>(0, spanMs() - visibleMs()));
}

// ---- hit testing ------------------------------------------------------------

int TimelineView::clipAtPoint(const QPoint &p, int *trackOut) const
{
	const int track = laneAtY(p.y());
	if (trackOut)
		*trackOut = track;
	if (track < 0)
		return -1;
	const TlTrack &t = model_.tracks[track];
	for (int i = t.clips.size() - 1; i >= 0; --i)
		if (clipRect(track, i).contains(p))
			return i;
	return -1;
}

TimelineView::DropTarget TimelineView::dropTargetAt(int y, TlTrack::Kind kind) const
{
	DropTarget d;
	const int np = model_.pictureTrackCount();
	// Picture tracks occupy [0,np), audio [np,n). A clip can only land in its
	// own group, and a new track can only be inserted inside that group's range.
	const int lo = TimelineModel::isPictureKind(kind) ? 0 : np;
	const int hi = TimelineModel::isPictureKind(kind) ? np : model_.tracks.size();
	if (lo >= hi) { // no lane of this kind yet — the drop makes the first one
		d.newTrackAt = lo;
		return d;
	}
	const int band = std::max(3, lp_.dropBandPx);
	const auto bandForLane = [this, kind, band](int track) {
		// Leave at least half of a short FX lane available for effect clips.
		if (kind == TlTrack::Kind::Effect && model_.tracks[track].kind == kind)
			return std::min(band, laneHeight(track) / 4);
		return band;
	};
	const QRect first = laneRect(lo);
	const QRect last = laneRect(hi - 1);

	if (y < first.top() + bandForLane(lo)) {
		d.newTrackAt = lo; // above the top lane of the group
		return d;
	}
	if (y > last.bottom() - bandForLane(hi - 1)) {
		d.newTrackAt = hi; // below the bottom lane of the group
		return d;
	}
	for (int i = lo; i < hi; ++i) {
		const QRect l = laneRect(i);
		if (y < l.top() || y > l.bottom())
			continue;
		const int laneBand = bandForLane(i);
		if (y < l.top() + laneBand && i > lo) {
			d.newTrackAt = i; // between i-1 and i
			return d;
		}
		if (y > l.bottom() - laneBand && i + 1 < hi) {
			d.newTrackAt = i + 1;
			return d;
		}
		d.track = i;
		return d;
	}
	// In a gap between lanes: insert there.
	for (int i = lo; i + 1 < hi; ++i)
		if (y > laneRect(i).bottom() && y < laneRect(i + 1).top()) {
			d.newTrackAt = i + 1;
			return d;
		}
	d.track = std::clamp(laneAtY(y), lo, hi - 1);
	return d;
}

int TimelineView::insertYFor(int newTrackAt) const
{
	if (model_.tracks.isEmpty())
		return contentRect().y();
	if (newTrackAt <= 0)
		return laneRect(0).top() - lp_.laneGap / 2;
	if (newTrackAt >= model_.tracks.size())
		return laneRect(model_.tracks.size() - 1).bottom() + lp_.laneGap / 2;
	return laneRect(newTrackAt).top() - lp_.laneGap / 2;
}

QRect TimelineView::headerToggleRect(int track, HeaderHit which) const
{
	const QRect h = trackHeaderRect(track);
	const int sz = 16;
	const int y = h.bottom() - sz - 3;
	int slot = 0;
	switch (which) {
	case HeaderHit::Lock:
		slot = 0;
		break;
	case HeaderHit::Hide:
		slot = 1;
		break;
	case HeaderHit::Mute:
		// After Hide when the lane has one, else in its place.
		slot = TlTrack::kindCanHide(model_.tracks[track].kind) ? 2 : 1;
		break;
	case HeaderHit::Solo:
		slot = TlTrack::kindCanHide(model_.tracks[track].kind) ? 3 : 2;
		break;
	default:
		return QRect();
	}
	return QRect(h.x() + 8 + slot * (sz + 4), y, sz, sz);
}

QRect TimelineView::headerGainRect(int track) const
{
	if (track < 0 || track >= model_.tracks.size() ||
	    !TlTrack::kindHasSound(model_.tracks[track].kind))
		return QRect();
	// Top right of the header, beside the name: the row the toggles are on is
	// full, and the name is left-aligned, so this corner is the free one.
	const QRect h = trackHeaderRect(track);
	const int w = 34, ht = 14;
	return QRect(h.right() - w - 4, h.y() + 2, w, ht);
}

TimelineView::HeaderHit TimelineView::headerHitAt(int track, const QPoint &p) const
{
	if (track < 0 || track >= model_.tracks.size())
		return HeaderHit::None;
	const TlTrack::Kind k = model_.tracks[track].kind;
	if (headerToggleRect(track, HeaderHit::Lock).contains(p))
		return HeaderHit::Lock;
	if (TlTrack::kindCanHide(k) && headerToggleRect(track, HeaderHit::Hide).contains(p))
		return HeaderHit::Hide;
	if (TlTrack::kindCanMute(k) && headerToggleRect(track, HeaderHit::Mute).contains(p))
		return HeaderHit::Mute;
	if (TlTrack::kindHasSound(k) && headerToggleRect(track, HeaderHit::Solo).contains(p))
		return HeaderHit::Solo;
	return HeaderHit::None;
}

void TimelineView::setTrackGain(int index, double gain)
{
	if (index < 0 || index >= model_.tracks.size())
		return;
	TlTrack &t = model_.tracks[index];
	if (!TlTrack::kindHasSound(t.kind))
		return;
	gain = std::clamp(gain, 0.0, 2.0);
	if (qAbs(gain - t.gain) < 1e-9)
		return;
	t.autoLane = false; // a lane you have set a level on is yours
	t.gain = gain;
	update();
	commitEdit(); // rebuilds the mix, records the undo step
}

void TimelineView::setTrackSolo(int index, bool on)
{
	if (index < 0 || index >= model_.tracks.size())
		return;
	TlTrack &t = model_.tracks[index];
	if (!TlTrack::kindHasSound(t.kind) || t.solo == on)
		return;
	t.autoLane = false;
	t.solo = on;
	update();
	commitEdit();
}

void TimelineView::promptTrackGain(int track)
{
	if (track < 0 || track >= model_.tracks.size())
		return;
	bool ok = false;
	const int pct = QInputDialog::getInt(this, QStringLiteral("Track gain"),
					     QStringLiteral("Level for the whole track (100% = as recorded):"),
					     gainPercent(model_.tracks[track].gain), 0, 200, 5, &ok);
	if (ok)
		setTrackGain(track, pct / 100.0);
}

void TimelineView::showTrackMenu(int track, const QPoint &globalPos, qint64 atOutMs)
{
	if (track < 0 || track >= model_.tracks.size())
		return;
	TlTrack &t = model_.tracks[track];
	const bool canHide = TlTrack::kindCanHide(t.kind);
	const bool canMute = TlTrack::kindCanMute(t.kind);

	QMenu menu(this);
	menu.setObjectName(QStringLiteral("timelineTrackMenu"));
	auto *pasteInstance = menu.addAction(QStringLiteral("Paste as instance"));
	pasteInstance->setObjectName(QStringLiteral("pasteRandomClipInstanceAction"));
	disableBecause(pasteInstance, canPasteInstances_, QStringLiteral("Copy a Random Clip first."));
	auto *audio = new QMenu(QStringLiteral("Audio and captions"), &menu);
	auto *rippleMenu = new QMenu(QStringLiteral("Ripple"), &menu);
	auto *appearance = new QMenu(QStringLiteral("Appearance"), &menu);
	auto *arrange = new QMenu(QStringLiteral("Arrange tracks"), &menu);
	// An effect track's whole purpose is to carry effects, so putting one on it
	// is the first thing its menu should offer. The entry opens the same
	// searchable picker as the Inspector's Add Component: type a few letters,
	// Enter. (It opens after this menu closes; a popup inside a popup is a
	// fight over the mouse.)
	QAction *addFxClip = nullptr;
	if (t.kind == TlTrack::Kind::Effect && !t.locked) {
		addFxClip = menu.addAction(QStringLiteral("Add effect…"));
	}
	QAction *subsTrack = nullptr;
	if (t.kind == TlTrack::Kind::Audio && !t.autoSounds && !t.clips.isEmpty()) {
		subsTrack = audio->addAction(QStringLiteral("Generate subtitles for this track…"));
		subsTrack->setToolTip(QStringLiteral("Transcribe every clip on this lane into caption clips."));
	}
	QAction *freezeSounds = nullptr;
	if (t.autoSounds) {
		freezeSounds = audio->addAction(QStringLiteral("Convert to normal clips"));
		freezeSounds->setToolTip(QStringLiteral(
			"This is the Sounds lane: its clips are made by the sound rules and remade on "
			"every change, so they cannot be moved by hand. Converting hands them to you as "
			"ordinary audio clips and removes the rules."));
		menu.setToolTipsVisible(true);
	}
	QAction *lock = menu.addAction(t.locked ? QStringLiteral("Unlock track")
						: QStringLiteral("Lock track"));
	QAction *hide = canHide ? menu.addAction(t.hidden ? QStringLiteral("Show track")
							  : QStringLiteral("Hide track"))
				: nullptr;
	if (!audio->isEmpty())
		audio->addSeparator();
	QAction *mute = canMute ? audio->addAction(t.muted ? QStringLiteral("Unmute track")
							 : QStringLiteral("Mute track"))
				: nullptr;
	// Solo and gain sit with Mute: the three sound controls, in the order the
	// header chips have them.
	const bool hasSound = TlTrack::kindHasSound(t.kind);
	QAction *solo = hasSound ? audio->addAction(t.solo ? QStringLiteral("Unsolo track")
							 : QStringLiteral("Solo track"))
				 : nullptr;
	QAction *gainAct = hasSound ? audio->addAction(QStringLiteral("Track gain… (%1%)")
							     .arg(gainPercent(t.gain)))
				    : nullptr;
	QAction *ripple = rippleMenu->addAction(QStringLiteral("Auto ripple on delete"));
	QAction *speedRipple = rippleMenu->addAction(QStringLiteral("Auto ripple on speed change"));
	speedRipple->setObjectName(QStringLiteral("timelineTrackRippleSpeed"));
	speedRipple->setCheckable(true);
	speedRipple->setChecked(t.rippleSpeed);
	speedRipple->setToolTip(QStringLiteral(
		"When a clip's speed changes, following clips on this track move by its duration change. "
		"Faster playback pulls them earlier; slower playback pushes them later. Existing gaps and overlaps are kept."));
	menu.setToolTipsVisible(true);
	// Close every gap now, rather than only as clips are deleted.
	QAction *forceRip = rippleMenu->addAction(QStringLiteral("Force ripple (remove gaps)"));
	{
		TlTrack probe = t;
		disableBecause(forceRip, !t.locked && closeTrackGaps(probe) > 0,
			       t.locked ? QStringLiteral("The track is locked.")
					: QStringLiteral("There are no gaps between this track's clips."));
	}
	QAction *forceRipWithTransitions = nullptr;
	if (t.kind == TlTrack::Kind::Video) {
		forceRipWithTransitions = rippleMenu->addAction(QStringLiteral("Force ripple (remove gaps and transitions)"));
		TlTrack probe = t;
		disableBecause(forceRipWithTransitions, !t.locked && closeTrackGaps(probe, true) > 0,
			       t.locked ? QStringLiteral("The track is locked.")
					: QStringLiteral("There are no gaps or overlaps between this track's clips."));
	}
	ripple->setCheckable(true);
	ripple->setChecked(t.ripple);
	QAction *rename = appearance->addAction(QStringLiteral("Rename track…"));
	QAction *colour = appearance->addAction(QStringLiteral("Track colour…"));
	QAction *reroll = appearance->addAction(QStringLiteral("Random colour"));
	QAction *moveUp = nullptr, *moveDown = nullptr;
	// Move up / down, for the keyboard-and-menu route to what dragging the
	// header does. Greyed at the edge of the lane's own group rather than
	// hidden, so the edge is visible as an edge.
	{
		const bool picture = TimelineModel::isPictureKind(t.kind);
		const int np = model_.pictureTrackCount();
		const int lo = picture ? 0 : np;
		const int hi = picture ? np : int(model_.tracks.size());
		moveUp = arrange->addAction(QStringLiteral("Move track up"));
		disableBecause(moveUp, track > lo,
			       QStringLiteral("This lane is already the top one of its group. Picture "
					      "lanes stay above audio lanes."));
		moveDown = arrange->addAction(QStringLiteral("Move track down"));
		disableBecause(moveDown, track < hi - 1,
			       QStringLiteral("This lane is already the bottom one of its group. Picture "
					      "lanes stay above audio lanes."));
	}
	QAction *addAbove = arrange->addAction(QStringLiteral("Add track above"));
	QAction *addBelow = arrange->addAction(QStringLiteral("Add track below"));
	// An effect track can only go among the picture tracks: where it sits is
	// what decides which tracks it grades.
	QAction *addFx = TimelineModel::isPictureKind(t.kind)
				 ? arrange->addAction(QStringLiteral("Add effect track above"))
				 : nullptr;
	menu.addSeparator();
	for (QMenu *submenu : {audio, rippleMenu, appearance, arrange})
		if (!submenu->isEmpty()) {
			menu.addMenu(submenu);
			explainDisabled(submenu);
		}
	menu.addSeparator();
	QAction *del = menu.addAction(QStringLiteral("Delete track"));
	explainDisabled(&menu);

	QAction *chosen = menu.exec(globalPos);
	if (!chosen)
		return;
	if (chosen == pasteInstance) {
		emit pasteInstanceRequested(atOutMs);
		return;
	}
	if (addFxClip && chosen == addFxClip) {
		addEffectClipAt(track, atOutMs);
		return;
	}
	// Anything set on a lane from here makes it the user's: a lane you have
	// locked, hidden, named or coloured is not one to be tidied away because
	// its last clip moved.
	t.autoLane = false;
	if (freezeSounds && chosen == freezeSounds) {
		emit freezeSoundsRequested();
		return;
	}
	if (subsTrack && chosen == subsTrack) {
		// Select every clip on the lane, then transcribe the selection.
		extraSel_.clear();
		selTrack_ = track;
		selClip_ = 0;
		selTransition_ = false;
		for (int i = 1; i < model_.tracks[track].clips.size(); ++i)
			extraSel_.insert({track, i});
		emit selectionChanged(selTrack_, selClip_);
		update();
		emit subtitlesRequested();
		return;
	}
	if (chosen == lock) {
		t.locked = !t.locked;
	} else if (hide && chosen == hide) {
		t.hidden = !t.hidden;
	} else if (mute && chosen == mute) {
		t.muted = !t.muted;
	} else if (solo && chosen == solo) {
		setTrackSolo(track, !t.solo);
		return;
	} else if (gainAct && chosen == gainAct) {
		promptTrackGain(track); // commits on its own, or not at all
		return;
	} else if (chosen == ripple) {
		t.ripple = !t.ripple;
	} else if (chosen == speedRipple) {
		t.rippleSpeed = !t.rippleSpeed;
	} else if (chosen == forceRip || chosen == forceRipWithTransitions) {
		forceRipple(track, chosen == forceRipWithTransitions); // commits on its own
		return;
	} else if (chosen == rename) {
		bool ok = false;
		const QString n = QInputDialog::getText(this, QStringLiteral("Rename track"),
							QStringLiteral("Track name:"),
							QLineEdit::Normal, t.name, &ok)
					  .trimmed();
		if (!ok)
			return;
		renameTrack(track, n);
		return;
	} else if (chosen == colour) {
		// Live, and by index rather than through `t`: the reference points into
		// the track vector, and repainting between every movement is the point.
		const int ti = track;
		const QColor before = t.color;
		pickColorLive(this, QStringLiteral("Track colour"), before,
			      [this, ti](const QColor &c) {
				      if (ti >= 0 && ti < model_.tracks.size()) {
					      model_.tracks[ti].color = c;
					      update();
				      }
			      });
	} else if (chosen == reroll) {
		t.color = randomPastel();
	} else if (chosen == moveUp) {
		moveTrack(track, track - 1); // before the lane above
		return;
	} else if (chosen == moveDown) {
		moveTrack(track, track + 2); // after the lane below
		return;
	} else if (chosen == addAbove) {
		addTrack(t.kind, track);
		return;
	} else if (chosen == addBelow) {
		addTrack(t.kind, track + 1);
		return;
	} else if (addFx && chosen == addFx) {
		addTrack(TlTrack::Kind::Effect, track);
		return;
	} else if (chosen == del) {
		deleteTrack(track);
		return;
	}
	update();
	commitEdit();
}

// ---- transitions (clip overlaps) --------------------------------------------

QRect TimelineView::transitionRect(int track, int incoming) const
{
	if (track < 0 || track >= model_.tracks.size())
		return {};
	const TlTrack &t = model_.tracks[track];
	if (incoming < 0 || incoming >= t.clips.size())
		return {};
	return transitionRect(track, incoming, t.overlapBefore(incoming));
}

QRect TimelineView::transitionRect(int track, int incoming, qint64 span) const
{
	if (track < 0 || track >= model_.tracks.size())
		return {};
	const TlTrack &t = model_.tracks[track];
	if (incoming < 0 || incoming >= t.clips.size())
		return {};
	if (span <= 0)
		return {};
	const TlClip &c = t.clips[incoming];
	const QRect lane = laneRect(track);
	const int x0 = msToX(c.outStartMs);
	const int x1 = msToX(c.outStartMs + span);
	return QRect(x0, lane.y() + 2, std::max(2, x1 - x0), lane.height() - 4);
}

int TimelineView::transitionAtPoint(const QPoint &p, int *trackOut) const
{
	const int track = laneAtY(p.y());
	if (track < 0 || track >= model_.tracks.size())
		return -1;
	const TlTrack &t = model_.tracks[track];
	if (t.kind != TlTrack::Kind::Video)
		return -1; // only picture tracks show a transition
	// One sweep for the track, not one scan per clip: this runs on every single
	// mouse-move over the timeline.
	const QVector<qint64> spans = t.overlapsBefore();
	for (int i = 0; i < t.clips.size(); ++i) {
		if (spans[i] <= 0 || !t.clips[i].transition.enabled)
			continue;
		if (transitionRect(track, i, spans[i]).contains(p)) {
			if (trackOut)
				*trackOut = track;
			return i;
		}
	}
	return -1;
}

void TimelineView::drawTransition(QPainter &p, int track, int incoming, qint64 span) const
{
	const QRect r = transitionRect(track, incoming, span);
	if (r.isEmpty() || r.right() < contentRect().x() || r.x() > contentRect().right())
		return;
	const bool sel = selTransition_ && selTrack_ == track && selClip_ == incoming;
	const bool hot = hoverTrTrack_ == track && hoverTrClip_ == incoming;

	p.save();
	p.setClipRect(contentRect());
	// A shaded band so the overlap is unmistakably a region, not just two clips
	// that happen to touch.
	p.setPen(Qt::NoPen);
	p.setBrush(QColor(0xff, 0xff, 0xff, sel ? 62 : (hot ? 42 : 26)));
	p.drawRect(r);
	// The classic crossing diagonals: one line falling, one rising, so which
	// clip is leaving and which arriving is readable at a glance.
	p.setPen(QPen(QColor(0xff, 0xff, 0xff, sel ? 235 : 165), sel ? 2 : 1));
	p.drawLine(r.topLeft(), r.bottomRight());
	p.drawLine(r.bottomLeft(), r.topRight());
	p.setPen(QPen(QColor(0xff, 0xff, 0xff, sel ? 220 : 120), 1));
	p.drawLine(r.topLeft(), r.bottomLeft());
	p.drawLine(r.topRight(), r.bottomRight());
	// Name it when there is room, so a wipe is not mistaken for a crossfade.
	if (r.width() > 64) {
		p.setFont(clipFont_);
		p.setPen(QColor(0xff, 0xff, 0xff, 220));
		p.drawText(r, Qt::AlignCenter,
			   p.fontMetrics().elidedText(
				   QString::fromLatin1(
					   transitionName(model_.tracks[track].clips[incoming].transition.type)),
				   Qt::ElideRight, r.width() - 8));
	}
	p.restore();
}

// Which split seam the pointer is over, if any. Repaints only on a change: this
// runs on every mouse-move across the whole widget.
void TimelineView::updateHoverSeam(const QPoint &pos)
{
	int track = laneAtY(pos.y());
	qint64 best = -1;
	if (track >= 0 && track < model_.tracks.size() && !model_.tracks[track].hidden) {
		// A few pixels either side, not an exact hit: a 1px line is not
		// something anyone can put a cursor on, and the point is to confirm what
		// you are near rather than to select it.
		constexpr int kSeamHoverPx = 4;
		int bestDx = kSeamHoverPx + 1;
		for (const qint64 ms : model_.tracks[track].splitSeams()) {
			const int dx = std::abs(msToX(ms) - pos.x());
			if (dx <= kSeamHoverPx && dx < bestDx) {
				bestDx = dx;
				best = ms;
			}
		}
	}
	if (best < 0)
		track = -1;
	if (track == hoverSeamTrack_ && best == hoverSeamMs_)
		return;
	hoverSeamTrack_ = track;
	hoverSeamMs_ = best;
	update();
}

// The mark left where a clip was cut in two.
//
// Every clip boundary already shows a valley -- two rounded corners facing each
// other across the gap clipPaintRect leaves. That says "something ends here".
// This says something narrower and more useful: these two were ONE clip, and
// the cut is yours. Two unrelated pieces of footage that happen to abut get the
// valley and nothing else, so the two cases stop looking identical.
//
// Drawn after the clips and inside the same content clip, because it belongs to
// neither half -- the same reasoning as the transition band above it.
void TimelineView::drawSplitSeams(QPainter &p, int track) const
{
	const TlTrack &t = model_.tracks[track];
	if (t.hidden)
		return;
	const QVector<qint64> seams = t.splitSeams();
	if (seams.isEmpty())
		return;
	const QRect lane = laneRect(track);
	const QRect content = contentRect();
	const int y0 = lane.y() + 3, y1 = lane.bottom() - 3;

	for (const qint64 ms : seams) {
		const int x = msToX(ms);
		if (x < content.x() - 2 || x > content.right() + 2)
			continue;
		// Brighter while the pointer is near it, so hovering a seam confirms
		// which one you are about to trim rather than leaving you counting
		// pixels between two clips of the same colour.
		const bool near = hoverSeamTrack_ == track && hoverSeamMs_ == ms;
		QColor c = cl_.splitSeam;
		c.setAlpha(near ? 255 : 170);
		p.setPen(QPen(c, std::max(1, lp_.splitSeamW)));
		p.drawLine(x, y0, x, y1);
		// Caps: two short ticks that close the valley top and bottom, so the
		// seam reads as one mark rather than as a gap that happens to be lit.
		p.drawLine(x - 2, y0, x + 2, y0);
		p.drawLine(x - 2, y1, x + 2, y1);
	}
}

void TimelineView::removeSelectedTransition()
{
	if (!selTransition_ || selTrack_ < 0 || selTrack_ >= model_.tracks.size())
		return;
	TlTrack &t = model_.tracks[selTrack_];
	if (t.locked || selClip_ < 0 || selClip_ >= t.clips.size())
		return;
	const qint64 span = t.overlapBefore(selClip_);
	if (span <= 0)
		return;
	// The overlap IS the transition, so removing one means closing the overlap:
	// slide the incoming clip (and everything after it on this track) right by
	// the overlap, leaving the two butted together.
	const qint64 from = t.clips[selClip_].outStartMs;
	for (TlClip &c : t.clips)
		if (c.outStartMs >= from)
			c.outStartMs += span;
	selTransition_ = false;
	clampView();
	updateGeometry();
	update();
	emit selectionChanged(selTrack_, selClip_);
	commitEdit();
}

qint64 TimelineView::snap(qint64 ms, int ignoreTrack, int ignoreClip, bool *hit) const
{
	if (hit)
		*hit = false;
	if (!snap_)
		return ms;
	const qint64 tol = xToMs(contentRect().x() + lp_.snapPx) - xToMs(contentRect().x());
	qint64 best = ms;
	qint64 bestD = tol + 1;
	auto consider = [&](qint64 cand) {
		const qint64 d = std::llabs(cand - ms);
		if (d <= tol && d < bestD) {
			bestD = d;
			best = cand;
		}
	};
	consider(0);
	if (playheadMs_ >= 0 && mode_ != Mode::MarkerDrag)
		consider(playheadMs_);
	// Markers. A marker is a moment you noted ON PURPOSE -- the beat, the click,
	// the word -- so it is the strongest thing on the timeline to line something
	// up with. Until it was a candidate here it was decoration: you could see
	// the flag and drag a clip straight through it.
	for (const qint64 mk : model_.markers)
		if (!(mode_ == Mode::MarkerDrag && !markerDragEnd_ && mk == markerDragFromMs_))
			consider(mk);
	// The automatic end belongs to a clip; the exclusions below must still be
	// able to ignore that clip's own edge while it moves or trims.
	if (model_.hasVideoEnd() && !(mode_ == Mode::MarkerDrag && markerDragEnd_))
		consider(model_.videoEndMs);
	// Every clip on every track is a candidate -- the magnet is deliberately
	// cross-track, so a cut on V2 can be lined up with one on V1.
	for (int ti = 0; ti < model_.tracks.size(); ++ti)
		for (int ci = 0; ci < model_.tracks[ti].clips.size(); ++ci) {
			if (ti == ignoreTrack && ci == ignoreClip)
				continue;
			// ...except the rest of a group being dragged. Those are moving by
			// the same delta, so their edges are not standing still and
			// snapping to one just pins the group to its own shape.
			if (mode_ == Mode::Move && dragStarts_.size() > 1 &&
			    dragStarts_.contains(qMakePair(ti, ci)))
				continue;
			const TlClip &cc = model_.tracks[ti].clips[ci];
			consider(cc.outStartMs);
			consider(cc.outEndMs());
			// Keyframes, of every kind. Lining a cut up with the moment a zoom
			// lands is the same job as lining it up with a marker.
			//
			// Not the keys of the clip whose OWN key is being dragged: those are
			// moving with the gesture (the one under the cursor is at the cursor,
			// so it would win every candidate and the key would never move), and
			// dropping one key onto another is a merge, not an alignment.
			if (mode_ == Mode::KeyDrag && ti == keyDrag_.track && ci == keyDrag_.clip)
				continue;
			forEachClipKeyTime(cc, [&](qint64 t) { consider(cc.outStartMs + t); });
		}
	if (hit)
		*hit = (bestD <= tol);
	return best;
}

void TimelineView::emitScrubAt(qint64 outMs)
{
	emit scrub(outMs);
	// Moving the playhead by hand is navigating too, and it is the moment you
	// most want to know which part of the project you are looking at.
	notifyView();
}

// ---- painting ---------------------------------------------------------------

QSize TimelineView::sizeHint() const
{
	// Every lane, so a fresh layout shows the whole stack when there is room.
	int h = 2 * lp_.margin + lp_.rulerH;
	const int n = std::max(2, int(model_.tracks.size()));
	for (int i = 0; i < n; ++i)
		h += (i < model_.tracks.size() ? laneHeight(i) : lp_.videoLaneH) + lp_.laneGap;
	return QSize(680, h);
}

QSize TimelineView::minimumSizeHint() const
{
	// The ruler and one lane: the rest scrolls (laneScroll). This used to be the
	// whole stack, which pinned the editing area's height and left the divider
	// above it nothing to move.
	return QSize(320, 2 * lp_.margin + lp_.rulerH + lp_.videoLaneH + lp_.laneGap);
}

QRect TimelineView::markerBandRect() const
{
	const QRect content = contentRect();
	return QRect(content.x(), lp_.margin, content.width(), std::max(10, lp_.rulerH - 14));
}

QString TimelineView::markerLabel(qint64 atMs) const
{
	const qint64 original = mode_ == Mode::MarkerDrag && !markerDragEnd_ && atMs == markerDragTimeMs_
		? markerDragFromMs_ : atMs;
	const QString custom = model_.markerLabels.value(original);
	return custom.isEmpty() ? QStringLiteral("Marker %1").arg(std::max(0, int(model_.markers.indexOf(original))) + 1)
				: custom;
}

QRect TimelineView::markerHandleRect(qint64 atMs, bool end) const
{
	const QRect band = markerBandRect();
	QFont f = font();
	f.setPixelSize(9);
	const QString label = end ? (model_.hasVideoEnd() || (mode_ == Mode::MarkerDrag && markerDragEnd_)
		? QStringLiteral("End") : QStringLiteral("End · auto")) : markerLabel(atMs);
	int w = std::clamp(QFontMetrics(f).horizontalAdvance(label) + 18, 28, 140);
	const int x = msToX(atMs);
	if (!end) {
		for (qint64 other : model_.markers) {
			if (mode_ == Mode::MarkerDrag && !markerDragEnd_ && other == markerDragFromMs_)
				other = markerDragTimeMs_;
			if (other > atMs)
				w = std::min(w, std::max(8, msToX(other) - x - 2));
		}
	}
	const int left = end && x - w >= band.left() ? x - w + 4 : x - 4;
	return QRect(left, band.top() + 1, w, std::max(8, band.height() - 2)).intersected(band);
}

TimelineView::MarkerHit TimelineView::markerAt(const QPoint &pos) const
{
	if (!markerBandRect().contains(pos))
		return {};
	MarkerHit best;
	int distance = std::numeric_limits<int>::max();
	for (qint64 at : model_.markers) {
		if (!markerHandleRect(at, false).contains(pos))
			continue;
		const int d = std::abs(pos.x() - msToX(at));
		if (d < distance) {
			best = {at, false};
			distance = d;
		}
	}
	const qint64 end = model_.durationMs();
	if (end > 0 && markerHandleRect(end, true).contains(pos) &&
	    std::abs(pos.x() - msToX(end)) <= distance)
		best = {end, true};
	return best;
}

void TimelineView::drawMarkers(QPainter &p) const
{
	const QRect content = contentRect();
	const QRect band = markerBandRect();
	const qint64 end = mode_ == Mode::MarkerDrag && markerDragEnd_ ? markerDragTimeMs_ : model_.durationMs();
	p.save();
	p.setClipRect(content);
	if (end > 0 && (model_.hasVideoEnd() || (mode_ == Mode::MarkerDrag && markerDragEnd_))) {
		const int x = std::max(content.left(), msToX(end));
		if (x <= content.right())
			p.fillRect(QRect(x, content.top(), content.right() - x + 1, content.height()), QColor(0, 0, 0, 45));
	}
	for (qint64 at : model_.markers) {
		if (mode_ == Mode::MarkerDrag && !markerDragEnd_ && at == markerDragFromMs_)
			at = markerDragTimeMs_;
		const int x = msToX(at);
		p.setPen(QPen(cl_.marker, 1, Qt::DotLine));
		p.drawLine(x, content.top(), x, content.bottom());
	}
	if (end > 0) {
		p.setPen(QPen(cl_.fade, 2));
		p.drawLine(msToX(end), content.top(), msToX(end), content.bottom());
	}
	p.restore();
	p.save();
	p.setClipRect(QRect(content.x(), lp_.margin, content.width(), lp_.rulerH));
	p.fillRect(band, cl_.gutter.lighter(112));
	p.setPen(cl_.border);
	p.drawLine(band.bottomLeft(), band.bottomRight());
	QFont labelFont = font();
	labelFont.setPixelSize(9);
	p.setFont(labelFont);
	const auto drawHandle = [&](qint64 at, bool isEnd, bool selected) {
		const int x = msToX(at);
		if (x < content.left() || x > content.right())
			return;
		const QRect r = markerHandleRect(at, isEnd);
		const QColor color = isEnd ? cl_.fade : cl_.marker;
		QColor fill = color;
		fill.setAlpha(selected ? 150 : 55);
		p.setBrush(fill);
		p.setPen(selected ? QColor(Qt::white) : color);
		p.drawRect(r.adjusted(0, 0, -1, -1));
		p.drawLine(x, band.top() + 1, x, band.bottom() - 1);
		const QString label = isEnd ? (model_.hasVideoEnd() || (mode_ == Mode::MarkerDrag && markerDragEnd_)
			? QStringLiteral("End") : QStringLiteral("End · auto")) : markerLabel(at);
		QRect text = r.adjusted(4, 0, -4, 0);
		p.setPen(QColor(0xef, 0xf2, 0xf5));
		p.drawText(text, Qt::AlignVCenter | Qt::AlignLeft,
			   QFontMetrics(labelFont).elidedText(label, Qt::ElideRight, text.width()));
	};
	for (qint64 at : model_.markers) {
		const bool selected = !selectedEndMarker_ && selectedMarkerMs_ == at;
		if (mode_ == Mode::MarkerDrag && !markerDragEnd_ && at == markerDragFromMs_)
			at = markerDragTimeMs_;
		drawHandle(at, false, selected);
	}
	if (end > 0)
		drawHandle(end, true, selectedEndMarker_);
	p.restore();
	p.setFont(labelFont);
	p.setPen(cl_.caption);
	p.drawText(QRect(lp_.margin + 4, band.top(), gutterWidth() - 10, band.height()),
		   Qt::AlignVCenter | Qt::AlignRight, QStringLiteral("Markers +"));
}

void TimelineView::drawRuler(QPainter &p) const
{
	const QRect c = contentRect();
	const QRect bar(c.x(), lp_.margin, c.width(), lp_.rulerH);
	p.fillRect(bar, cl_.gutter);
	const qint64 vis = visibleMs();
	static const qint64 kSteps[] = {200,   500,   1000,  2000,   5000,   10000,  15000, 30000,
					60000, 120000, 300000, 600000, 900000, 1800000, 3600000};
	const double msPerPx = double(vis) / std::max(1, c.width());
	const qint64 want = qint64(msPerPx * 80.0);
	qint64 step = kSteps[sizeof(kSteps) / sizeof(kSteps[0]) - 1];
	for (qint64 s : kSteps)
		if (s >= want) {
			step = s;
			break;
		}
	QFont f = p.font();
	f.setPixelSize(9);
	p.setFont(f);
	const qint64 first = (viewStart_ / step) * step;
	for (qint64 t = first; t <= viewStart_ + vis; t += step) {
		if (t < 0)
			continue;
		const int x = msToX(t);
		if (x < c.x() - 1 || x > c.right() + 1)
			continue;
		p.setPen(QColor(0xff, 0xff, 0xff, 40));
		p.drawLine(x, bar.top(), x, height() - lp_.margin); // faint gridline
		p.setPen(cl_.caption);
		p.drawText(x + 2, bar.bottom() - 4, timeTextRuler(t));
	}
}

void TimelineView::ensureFonts() const
{
	if (fontsForPx_ == lp_.segFontPx)
		return;
	fontsForPx_ = lp_.segFontPx;
	hdrFont_ = font();
	hdrFont_.setPixelSize(11);
	hdrFont_.setBold(true);
	toggleFont_ = font();
	toggleFont_.setPixelSize(11);
	toggleFont_.setBold(false);
	clipFont_ = font();
	clipFont_.setPixelSize(std::max(6, lp_.segFontPx));
}

namespace {
// Antialiasing, on only where something curved is being drawn.
//
// A timeline is overwhelmingly axis-aligned rectangles and text, and
// antialiasing costs a third of the whole paint whether or not there is a curve
// in it -- measured at 1600x420: 5.3 ms against 3.0 for a small project, 10.5
// against 6.9 for a dense one. That is paid on every mouse-move of every drag,
// which is the most interaction-sensitive path in the editor.
//
// Text is unaffected: Qt antialiases glyphs under the separate
// TextAntialiasing hint, which stays on.
struct AaOn {
	QPainter &p;
	explicit AaOn(QPainter &pp) : p(pp) { p.setRenderHint(QPainter::Antialiasing, true); }
	~AaOn() { p.setRenderHint(QPainter::Antialiasing, false); }
};
} // namespace

void TimelineView::drawClip(QPainter &p, int track, int clip, bool silent) const
{
	const TlTrack &t = model_.tracks[track];
	const TlClip &c = t.clips[clip];
	const bool isText = c.type == TlClip::Type::Text;
	const bool isImage = c.type == TlClip::Type::Image;
	const bool isFx = c.type == TlClip::Type::Effect;
	const bool missing = !isText && !isFx && missingSources_.contains(c.sourceId);
	const bool video = t.kind == TlTrack::Kind::Video && !isText && !isImage && !isFx;
	const bool sel = isSelected(track, clip);
	const QRect r = clipPaintRect(track, clip);
	// Scrolled-away clips cost the same as visible ones otherwise: the painter
	// clips the output, but the filmstrip tiling and the per-pixel waveform loop
	// below still run in full. On a long timeline that is most of the paint.
	const QRect content = contentRect();
	if (r.right() < content.x() || r.x() > content.right())
		return;
	p.setPen(Qt::NoPen);
	// Clips take their track's colour (selection brightens it); text clips get a
	// slight violet lean so they still read as captions.
	QColor fill = t.color.isValid() ? t.color
					: (t.kind == TlTrack::Kind::Video ? cl_.videoClip : cl_.audioClip);
	// An effect clip must not be mistakable for footage: it always takes the
	// palette's effect colour, ignoring the track tint, and a disabled one is
	// drained so "off" reads at a glance.
	if (isFx) {
		fill = cl_.effectClip;
		if (!c.fx.enabled)
			fill = QColor::fromHsv(fill.hue(), fill.saturation() / 3, fill.value() * 2 / 3);
	}
	if (isText)
		fill = QColor::fromHsv(fill.hue(), fill.saturation(), fill.value()).darker(105);
	if (sel)
		fill = fill.lighter(145);
	// A lane that is out of the picture or out of the mix -- muted, or soloed
	// out by another lane -- paints dim. (An effect lane has no sound, and
	// trackAudible says so; only its `hidden` counts there.)
	if (t.hidden || silent)
		fill = fill.darker(160);
	p.setBrush(fill);

	// A clip with nothing inside it — no filmstrip, no waveform, no keyframes,
	// no fades, too narrow for a label — is just a rounded rectangle, and zoomed
	// out that is most of them. Painting it as one call instead of a fill path,
	// a clip path and a border path is three rasterisations saved per clip.
	const bool dragging = (mode_ == Mode::Move && dragMoved_) || fileDrag_;
	// Below this a clip has no room for anything INSIDE it: a waveform, a
	// filmstrip tile or a keyframe pip drawn across a handful of pixels is
	// noise, and drawing it costs a QPainterPath, a clip-path change and a
	// save/restore per clip -- by far the most expensive thing in the paint.
	// A dense timeline is mostly clips this narrow.
	constexpr int kMinWidthForContents = 10;
	const bool roomInside = r.width() >= kMinWidthForContents;
	const bool wantsInside =
		isFx ||
		(roomInside && (((video || isImage) && srcThumbs_.contains(c.sourceId)) ||
				!c.peaks.isEmpty() ||
				(!dragging && clipHasKeys(c)) || clipTakesFades(track, clip))) ||
		(!dragging && r.width() >= 28);
	if (!wantsInside) {
		p.setPen(sel ? QPen(cl_.accent, 2) : QPen(cl_.border, 1));
		{
			AaOn aa(p);
			p.drawRoundedRect(r, lp_.clipRadius, lp_.clipRadius);
		}
		return;
	}

	QPainterPath path;
	path.addRoundedRect(r, lp_.clipRadius, lp_.clipRadius);
	{
		AaOn aa(p);
		p.drawPath(path);
	}

	p.save();
	// IntersectClip, not the default ReplaceClip. The caller has already clipped
	// the painter to the content area precisely so a clip starting left of the
	// visible range cannot paint over the track headers -- and replacing the
	// region here threw that away, which is how the filmstrip of a scrolled-off
	// clip ended up drawn across the gutter's name and L/H/M toggles.
	p.setClipPath(path, Qt::IntersectClip);
	if (video) {
		const auto it = srcThumbs_.constFind(c.sourceId);
		const qint64 sdur = srcThumbDur_.value(c.sourceId, 0);
		if (it != srcThumbs_.constEnd() && !it.value().isEmpty() && sdur > 0) {
			const QVector<QImage> &strip = it.value();
			const double aspect = srcAspect_.value(c.sourceId, 16.0 / 9.0);
			const int th = r.height() - 2;
			const int tileW = std::max(8, int(th * aspect));
			// Tiles are blitted from a cache of pre-scaled pixmaps. drawImage
			// with a target rect rescales the thumb on EVERY paint -- and this
			// widget paints 30 times a second during playback. The other two
			// timelines have cached their strips for a long time; this one,
			// the one with the most lanes, was the only one still rescaling.
			const QVector<QPixmap> &pix = scaledStrip(c.sourceId, strip, tileW, th);
			// Start at the first tile at or before the visible edge (tiles must stay
			// on their original grid, or they'd shift as the view scrolls).
			const int x0 = r.x() + 1;
			const int lastVis = std::min(r.right() - 1, content.right() + tileW + 1);
			// One tile per DISTINCT frame. Stepping by tile width repeated the
			// same thumbnail once a clip was zoomed past the strip's resolution;
			// this spaces them out instead, each at the moment it came from
			// (see Filmstrip.hpp).
			for (const StripTile &t :
			     filmstripTiles(int(strip.size()), sdur, c.srcStartMs, c.srcLenMs(), x0,
					    std::max(1, r.width()), tileW, 1, content.x(), lastVis)) {
				if (t.index < pix.size() && !pix[t.index].isNull())
					p.drawPixmap(QPoint(t.x, r.y() + 1), pix[t.index]);
			}
		}
	} else if (isImage) {
		// A still repeats across its clip, at the same tile size and aspect the
		// video filmstrip uses -- so a row of clips reads as one row whether the
		// pictures move or not. Repeated rather than stretched: stretching one
		// thumbnail across a long clip distorts it into a smear, and the clip's
		// LENGTH is a thing you read off the strip, which needs the tiles to be
		// a constant width whatever that length is.
		const auto it = srcThumbs_.constFind(c.sourceId);
		if (it != srcThumbs_.constEnd() && !it.value().isEmpty()) {
			const double aspect = srcAspect_.value(c.sourceId, 16.0 / 9.0);
			const int th = r.height() - 2;
			const int tileW = std::max(8, int(th * aspect));
			// Through the same pre-scaled pixmap cache: this widget repaints
			// 30 times a second during playback, and rescaling the still on
			// every one of those is exactly what that cache exists to avoid.
			const QVector<QPixmap> &pix = scaledStrip(c.sourceId, it.value(), tileW, th);
			if (!pix.isEmpty() && !pix.front().isNull()) {
				const int x0 = r.x() + 1;
				const int lastVis = std::min(r.right() - 1, content.right() + 1);
				// Start at the first tile at or before the visible edge, on
				// the clip's OWN grid -- tiles anchored to the viewport
				// would crawl sideways as the timeline scrolls.
				const int firstTile = std::max(0, (content.x() - x0) / tileW);
				for (int i = firstTile;; ++i) {
					const int x = x0 + i * tileW;
					if (x > lastVis)
						break;
					p.drawPixmap(QPoint(x, r.y() + 1), pix.front());
				}
			}
		}
	} else if (!c.peaks.isEmpty() && c.srcEndMs > 0) {
		p.setPen(QPen(cl_.waveform, 1));
		const int midY = r.center().y();
		const int halfH = r.height() / 2 - 3;
		const qint64 total = std::max<qint64>(1, srcThumbDur_.value(c.sourceId, c.srcEndMs));
		const int wx0 = std::max(r.left() + 1, content.x());
		const int wx1 = std::min(r.right() - 1, content.right() + 1);
		for (int x = wx0; x < wx1; ++x) {
			const double tt = double(x - r.left()) / std::max(1, r.width());
			const double srcFrac = double(c.srcStartMs + tt * c.srcLenMs()) / double(total);
			const int b = std::clamp<int>(int(srcFrac * c.peaks.size()), 0, c.peaks.size() - 1);
			const int hh = int(c.peaks[b] * halfH);
			p.drawLine(x, midY - hh, x, midY + hh);
		}
	}
	if (!dragging) {
		drawKeyPips(p, track, clip);
		drawVolumeLine(p, track, clip);
	}

	// Effect clip: a marker glyph and the effect's name, so what it does is
	// readable without selecting it. No filmstrip, no waveform -- it has neither.
	if (isFx) {
		p.setFont(clipFont_);
		p.setPen(c.fx.enabled ? QColor(0xf2, 0xf4, 0xf7) : cl_.caption);
		// Painted, not typed: the star this used to spell out is missing from
		// the default Windows UI font, so the badge showed a blank box.
		const int bs = std::min(11, r.height() - 6);
		if (bs > 4 && r.width() > bs + 12)
			paintGlyph(p, Glyph::Sparkle,
				   QRectF(r.x() + 5, r.center().y() - bs / 2.0, bs, bs),
				   c.fx.enabled ? QColor(0xf2, 0xf4, 0xf7) : cl_.caption);
		const int textX = (bs > 4 ? bs + 4 : 0);
		const QString label = QStringLiteral("%1%2").arg(effectClipLabel(c)).arg(
			c.fx.enabled ? QString() : QStringLiteral("  (off)"));
		p.setPen(c.fx.enabled ? QColor(0xf2, 0xf4, 0xf7) : cl_.caption);
		p.drawText(r.adjusted(5 + textX, 0, -4, 0), Qt::AlignVCenter | Qt::AlignLeft,
			   p.fontMetrics().elidedText(label, Qt::ElideRight,
						      r.width() - 9 - textX));
		// A downward chevron on the lower edge: this reaches DOWN the stack.
		p.setPen(QPen(QColor(0xff, 0xff, 0xff, 90), 1));
		for (int x = r.x() + 6; x < r.right() - 4; x += 10) {
			p.drawLine(x, r.bottom() - 4, x + 3, r.bottom() - 1);
			p.drawLine(x + 3, r.bottom() - 1, x + 6, r.bottom() - 4);
		}
	}

	// Fade envelopes (audio clips): drawn over the waveform, under the label.
	if (clipTakesFades(track, clip))
		drawFades(p, track, clip);

	// Label bar along the bottom.
	if (missing) {
		p.fillRect(r, QColor(100, 30, 35, 190));
		p.setFont(clipFont_);
		p.setPen(QColor(255, 190, 190));
		p.drawText(r.adjusted(3, 2, -3, -14), Qt::AlignCenter,
			   p.fontMetrics().elidedText(QStringLiteral("Missing"), Qt::ElideRight, r.width() - 6));
	}
	if (!dragging && !isFx && r.width() >= 28) {
		p.setFont(clipFont_);
		p.fillRect(QRect(r.x(), r.bottom() - 12, r.width(), 13), QColor(0, 0, 0, 150));
		p.setPen(missing ? QColor(255, 190, 190) : QColor(0xe6, 0xe6, 0xe6));
		QString what;
		if (missing) {
			what = QStringLiteral("Missing — %1").arg(missingSources_.value(c.sourceId));
		} else if (isText) {
			// The cased text, so the strip's label reads the way the
			// canvas does rather than showing what was typed.
			// A Random text says how many texts it has: "T ×3".
			const QString plain = tlPlainText(c.text);
			const qsizetype newline = plain.indexOf(QLatin1Char('\n'));
			const QString firstLine = plain.left(newline < 0 ? plain.size() : newline);
			what = (c.text.random ? QStringLiteral("T \u00D7%2  %1")
							.arg(firstLine)
							.arg(text_variations::optionsOf(c.text).size())
					      : QStringLiteral("T  %1").arg(firstLine));
		} else if (isImage) {
			what = QStringLiteral("IMG #%1").arg(c.sourceId);
		} else if (c.isRandomClip())
			// A Random clip says how many clips it has, and which one shows.
			what = QStringLiteral("\u00D7%1  #%2  (%3 of %1)")
				       .arg(c.clipOptions.size())
				       .arg(c.sourceId)
				       .arg(c.clipShown + 1);
		else
			what = QStringLiteral("#%1").arg(c.sourceId);
		const QString label =
			QStringLiteral("%1 · %2s").arg(what).arg(c.outDurationMs() / 1000.0, 0, 'f', 1);
		// A linked clip (TlClip::link) ends its label with a chain mark: it
		// moves with others, and the mark says so before a drag does.
		const int chainW = c.link != 0 && r.width() >= 44 ? 14 : 0;
		p.drawText(QRect(r.x() + 3, r.bottom() - 12, r.width() - 5 - chainW, 13),
			   Qt::AlignVCenter | Qt::AlignLeft,
			   p.fontMetrics().elidedText(label, Qt::ElideRight, r.width() - 5 - chainW));
		if (chainW > 0) {
			AaOn aaChain(p);
			p.setPen(QPen(QColor(0xe6, 0xe6, 0xe6), 1.4));
			p.setBrush(Qt::NoBrush);
			const QPointF mid(r.right() - 9.0, r.bottom() - 5.5);
			// Two links, overlapping, on the diagonal.
			p.save();
			p.translate(mid);
			p.rotate(-35.0);
			p.drawRoundedRect(QRectF(-6.0, -2.2, 7.0, 4.4), 2.2, 2.2);
			p.drawRoundedRect(QRectF(-1.0, -2.2, 7.0, 4.4), 2.2, 2.2);
			p.restore();
		}
	}
	const QRect star = favoriteRect(track, clip);
	if (!star.isEmpty()) {
		// The strongest Spark mark shows: an opening clip (a play sign), one
		// every video must include (an orange star), a favourite (gold).
		p.fillRect(star, QColor(0, 0, 0, 160));
		p.setPen(c.sparkOpener ? QColor(110, 220, 140)
			 : c.sparkMust ? QColor(255, 140, 40)
			 : c.favorite  ? QColor(255, 210, 70)
				       : QColor(Qt::white));
		p.drawText(star, Qt::AlignCenter,
			   c.sparkOpener ? QStringLiteral("▶")
			   : c.sparkMust || c.favorite ? QStringLiteral("★")
						       : QStringLiteral("☆"));
	}
	if (c.group && r.width() >= 24) {
		const QRect badge(r.right() - 17, r.bottom() - 27, 14, 13);
		p.fillRect(badge, QColor(0, 0, 0, 160));
		p.setPen(Qt::white);
		p.drawText(badge, Qt::AlignCenter, QStringLiteral("G"));
	}
	// Tags: a coloured dot each along the top-right, so a tagged clip is
	// visible from the timeline. Only as many as fit; hovering names them.
	if (!c.tags.isEmpty() && r.width() >= 24 && r.height() >= 14) {
		AaOn aaDots(p);
		const int d = std::max(2, lp_.tagDot);
		int x = r.right() - 4 - d;
		for (int id : c.tags) {
			const TlTag *tg = model_.tag(id);
			if (!tg)
				continue;
			if (x < r.x() + 4)
				break;
			p.setPen(QPen(QColor(0, 0, 0, 160), 1));
			p.setBrush(tg->color);
			p.drawEllipse(QRect(x, r.y() + 4, d, d));
			x -= d + std::max(0, lp_.tagDotGap);
		}
	}
	p.restore();

	p.setPen(sel ? QPen(cl_.accent, 2) : QPen(cl_.border, 1));
	p.setBrush(Qt::NoBrush);
	AaOn aa(p);
	p.drawRoundedRect(r, lp_.clipRadius, lp_.clipRadius);
}

// ---- fade handles -----------------------------------------------------------

namespace {
// Below this the grips would be bigger than the clip and just get in the way,
// so a clip this narrow shows its envelope but no handles.
constexpr int kFadeMinClipW = 26;
constexpr int kFadeGrip = 9;   // drawn size
constexpr int kFadeGrab = 14;  // clickable half-width, so short clips stay usable
} // namespace

bool TimelineView::clipTakesFades(int track, int clip) const
{
	if (track < 0 || track >= model_.tracks.size())
		return false;
	const TlTrack &t = model_.tracks[track];
	if (t.kind != TlTrack::Kind::Audio || clip < 0 || clip >= t.clips.size())
		return false;
	// Captions and stills carry no sound to fade.
	return t.clips[clip].type == TlClip::Type::Video;
}

QRect TimelineView::fadeHandleRect(int track, int clip, FadeSide side) const
{
	if (side == FadeSide::None || !clipTakesFades(track, clip))
		return {};
	const TlClip &c = model_.tracks[track].clips[clip];
	const QRect r = clipRect(track, clip);
	if (r.width() < kFadeMinClipW)
		return {};
	const double perMs = double(r.width()) / double(std::max<qint64>(1, c.outDurationMs()));
	const int x = (side == FadeSide::In)
			      ? r.left() + int(std::lround(c.fadeInMs * perMs))
			      : r.right() - int(std::lround(c.fadeOutMs * perMs));
	const int y = r.top() + 1;
	return QRect(x - kFadeGrip / 2, y, kFadeGrip, kFadeGrip);
}

TimelineView::FadeHit TimelineView::fadeHandleAt(const QPoint &pt) const
{
	// One lane can hold the hit, so find it before walking any clips. Without
	// this the search is every clip in the project on every mouse-move, and
	// each clipRect() underneath used to cost an O(clips) span scan of its own
	// -- 1200 clips meant well over a million operations per pointer motion.
	const SpanGuard span(this);
	const int hitLane = laneAtY(pt.y());
	if (hitLane < 0)
		return {};
	for (int ti = hitLane; ti <= hitLane; ++ti) {
		if (model_.tracks[ti].locked)
			continue;
		for (int ci = 0; ci < model_.tracks[ti].clips.size(); ++ci) {
			if (!clipTakesFades(ti, ci))
				continue;
			const QRect r = clipRect(ti, ci);
			// Only the top band of the clip belongs to the grips; the rest
			// still moves and trims the clip as before.
			if (pt.y() < r.top() || pt.y() > r.top() + kFadeGrab)
				continue;
			for (const FadeSide s : {FadeSide::In, FadeSide::Out}) {
				const QRect h = fadeHandleRect(ti, ci, s);
				if (h.isNull())
					continue;
				if (std::abs(pt.x() - h.center().x()) <= kFadeGrab / 2)
					return FadeHit{ti, ci, s};
			}
		}
	}
	return {};
}

namespace {
// The pip's own geometry. Grab is generous against draw, for the same reason
// the fade grip is: a marker you can see but cannot reliably hit is worse than
// no marker, and these sit in the top few pixels of a clip that is also
// draggable.
constexpr int kPipDraw = 4;   // half-width as drawn
constexpr int kPipGrabX = 6;  // half-width you can click
constexpr int kPipBandY = 11; // how far down the clip the pip band reaches
constexpr int kPipMinClipW = 12;
} // namespace

QPoint TimelineView::keyPipCenter(const QRect &r, qint64 tMs, qint64 durMs) const
{
	const double f = durMs > 0 ? std::clamp(double(tMs) / double(durMs), 0.0, 1.0) : 0.0;
	return QPoint(r.x() + int(f * r.width()), r.y() + 5);
}

void TimelineView::drawKeyPips(QPainter &p, int track, int clip) const
{
	const TlClip &c = model_.tracks[track].clips[clip];
	const qint64 dur = c.outDurationMs();
	if (dur <= 0)
		return;
	const QRect r = clipRect(track, clip);
	if (r.width() < kPipMinClipW)
		return;
	keyTimes_ = clipKeyTimes(c);
	if (keyTimes_.isEmpty())
		return;

	p.setPen(Qt::NoPen);
	const AaOn aa(p);
	for (const qint64 t : keyTimes_) {
		const QPoint ctr = keyPipCenter(r, t, dur);
		// The one being dragged is drawn brighter and a size up, so the pip
		// under the cursor is unmistakably the one that is moving -- on a dense
		// clip the neighbours are only a few pixels away.
		const KeyHit me{track, clip, t};
		const bool held = (keyDrag_.valid() && keyDrag_ == me) ||
				  (keyHover_.valid() && keyHover_ == me);
		const int h = held ? kPipDraw + 2 : kPipDraw;
		p.setBrush(held ? QColor(0xff, 0xff, 0xff) : QColor(0xff, 0xd4, 0x4f));
		QPainterPath d;
		d.moveTo(ctr.x(), ctr.y() - h);
		d.lineTo(ctr.x() + h, ctr.y());
		d.lineTo(ctr.x(), ctr.y() + h);
		d.lineTo(ctr.x() - h, ctr.y());
		d.closeSubpath();
		p.drawPath(d);
	}
}

TimelineView::KeyHit TimelineView::keyPipAt(const QPoint &pt) const
{
	// Same shape as fadeHandleAt: one lane can hold the hit, so the search is
	// that lane's clips rather than the project's.
	const SpanGuard span(this);
	const int lane = laneAtY(pt.y());
	if (lane < 0)
		return {};
	for (int ci = 0; ci < model_.tracks[lane].clips.size(); ++ci) {
		const TlClip &c = model_.tracks[lane].clips[ci];
		const qint64 dur = c.outDurationMs();
		if (dur <= 0)
			continue;
		const QRect r = clipRect(lane, ci);
		if (r.width() < kPipMinClipW)
			continue;
		// Only the top band belongs to the pips; everything below still moves
		// and trims the clip exactly as it did.
		if (pt.y() < r.top() || pt.y() > r.top() + kPipBandY)
			continue;
		if (pt.x() < r.left() - kPipGrabX || pt.x() > r.right() + kPipGrabX)
			continue;
		KeyHit best;
		int bestD = kPipGrabX + 1;
		forEachClipKeyTime(c, [&](qint64 t) {
			const int d = std::abs(pt.x() - keyPipCenter(r, t, dur).x());
			// `<` not `<=`: two keys the same distance away means the earlier
			// one wins, which is stable rather than dependent on the order the
			// four key stores happen to be visited in.
			if (d <= kPipGrabX && d < bestD) {
				bestD = d;
				best = KeyHit{lane, ci, t};
			}
		});
		if (best.valid())
			return best;
	}
	return {};
}

QPoint TimelineView::keyPipCenterForTest(int track, int clip, qint64 tMs) const
{
	if (track < 0 || track >= model_.tracks.size() || clip < 0 ||
	    clip >= model_.tracks[track].clips.size())
		return {};
	const TlClip &c = model_.tracks[track].clips[clip];
	return keyPipCenter(clipRect(track, clip), tMs, c.outDurationMs());
}

bool TimelineView::keyPipHitForTest(const QPoint &p, int *track, int *clip, qint64 *tMs) const
{
	const KeyHit h = keyPipAt(p);
	if (track)
		*track = h.track;
	if (clip)
		*clip = h.clip;
	if (tMs)
		*tMs = h.tMs;
	return h.valid();
}

namespace {
// The line's own geometry. Grab is generous against draw for the same reason
// every other handle here is: a 1px line you cannot reliably hit is worse than
// no line. kVolInset keeps the extremes on screen -- a level of 0 drawn exactly
// on the clip's bottom edge is a line you can neither see nor grab.
constexpr int kVolInset = 5;
constexpr int kVolGrab = 5;
constexpr int kVolMinClipH = 22;
constexpr int kVolMinClipW = 14;
constexpr int kVolSnapPx = 4; // how close to unity counts as unity
} // namespace

QRect TimelineView::volumeBand(int track, int clip) const
{
	if (!clipTakesFades(track, clip))
		return {}; // audio-track media clips: the same set that takes fades
	const QRect r = clipRect(track, clip);
	if (r.height() < kVolMinClipH || r.width() < kVolMinClipW)
		return {};
	return r.adjusted(0, kVolInset, 0, -kVolInset);
}

int TimelineView::volumeLineY(int track, int clip) const
{
	const QRect band = volumeBand(track, clip);
	if (band.isNull())
		return -1;
	const double v = std::clamp(model_.tracks[track].clips[clip].volume, 0.0, kMaxClipVolume);
	// Bottom is silence, top is the maximum.
	return band.bottom() - int(std::lround(v / kMaxClipVolume * band.height()));
}

double TimelineView::volumeForDrag(int track, int clip, int pressY, double fromVol, int y,
				   bool fine) const
{
	const QRect band = volumeBand(track, clip);
	if (band.isNull())
		return fromVol;
	const double perPx = kMaxClipVolume / double(std::max(1, band.height()));
	// Shift is the "let me place it exactly" modifier, as everywhere else on
	// this timeline. Here it does BOTH halves of exact: a quarter-speed drag,
	// and no snap to pull the result off what you chose.
	const double scale = fine ? 0.25 : 1.0;
	double v = std::clamp(fromVol + double(pressY - y) * perPx * scale, 0.0, kMaxClipVolume);
	// Unity is the value people want most of the time, and it sits in the
	// middle of a continuous range where nothing else would stop you on it.
	if (!fine && std::abs(v - 1.0) <= perPx * kVolSnapPx)
		v = 1.0;
	return v;
}

TimelineView::VolHit TimelineView::volumeLineAt(const QPoint &pt) const
{
	const SpanGuard span(this);
	const int lane = laneAtY(pt.y());
	if (lane < 0 || model_.tracks[lane].locked)
		return {};
	for (int ci = 0; ci < model_.tracks[lane].clips.size(); ++ci) {
		const QRect r = clipRect(lane, ci);
		if (pt.x() < r.left() || pt.x() > r.right())
			continue;
		const int y = volumeLineY(lane, ci);
		if (y < 0)
			continue;
		if (std::abs(pt.y() - y) <= kVolGrab)
			return VolHit{lane, ci};
	}
	return {};
}

void TimelineView::drawVolumeLine(QPainter &p, int track, int clip) const
{
	const QRect band = volumeBand(track, clip);
	if (band.isNull())
		return;
	const int y = volumeLineY(track, clip);
	const VolHit me{track, clip};
	const bool hot = (volDrag_.valid() && volDrag_ == me) || (volHover_.valid() && volHover_ == me);

	// The unity guide, so the line's height means something absolute rather
	// than only relative to itself. Drawn under the line and only when the
	// level is not already sitting on it.
	const int unityY = band.bottom() - band.height() / 2;
	if (std::abs(unityY - y) > 1) {
		p.setPen(QPen(QColor(0xff, 0xff, 0xff, 40), 1, Qt::DotLine));
		p.drawLine(band.left() + 1, unityY, band.right() - 1, unityY);
	}

	p.setPen(QPen(hot ? QColor(0xff, 0xff, 0xff) : QColor(0xff, 0xd4, 0x4f, 210), hot ? 3 : 2));
	p.drawLine(band.left() + 1, y, band.right() - 1, y);
}

int TimelineView::fadeMsForX(const TlClip &c, const QRect &r, int x, FadeSide side,
			     bool fine) const
{
	const qint64 dur = c.outDurationMs();
	const double msPerPx = double(dur) / double(std::max(1, r.width()));
	double ms = (side == FadeSide::In) ? (x - r.left()) * msPerPx : (r.right() - x) * msPerPx;
	// Shift is the "let me place it exactly" modifier, matching the rest of the
	// timeline; otherwise a fade lands on a frame like every other edit.
	if (!fine && snap_) {
		const double frame = 1000.0 / (fps_ > 1.0 ? fps_ : 30.0);
		ms = std::round(ms / frame) * frame;
	}
	return int(std::clamp<double>(ms, 0.0, double(dur)));
}

void TimelineView::drawFades(QPainter &p, int track, int clip) const
{
	const TlClip &c = model_.tracks[track].clips[clip];
	if (c.fadeInMs <= 0 && c.fadeOutMs <= 0 && !(fadeHover_.track == track && fadeHover_.clip == clip))
		return;
	const QRect r = clipRect(track, clip);
	if (r.width() < 6)
		return;
	const double perMs = double(r.width()) / double(std::max<qint64>(1, c.outDurationMs()));

	const QColor line = cl_.fade;
	const QColor wash(0x00, 0x00, 0x00, 110);

	auto envelope = [&](int fadeMs, FadeCurve curve, bool in) {
		if (fadeMs <= 0)
			return;
		const int w = std::max(1, int(std::lround(fadeMs * perMs)));
		const int x0 = in ? r.left() : r.right() - w;
		// Zoomed far out a sampled curve is a waste of segments and reads as a
		// smudge — a single straight line says the same thing.
		const int steps = (w < 18) ? 1 : std::min(w, 48);
		QPolygonF curvePts;
		for (int i = 0; i <= steps; ++i) {
			const double t = double(i) / steps;
			const double g = fadeGain(curve, in ? t : 1.0 - t);
			curvePts << QPointF(x0 + t * w, r.bottom() - g * (r.height() - 2));
		}
		QPolygonF filled = curvePts;
		filled << QPointF(x0 + w, r.top()) << QPointF(x0, r.top());
		p.setPen(Qt::NoPen);
		p.setBrush(wash);
		AaOn aa(p);
		p.drawPolygon(filled);
		p.setPen(QPen(line, 2));
		p.setBrush(Qt::NoBrush);
		p.drawPolyline(curvePts);
	};
	envelope(c.fadeInMs, c.fadeInCurve, true);
	envelope(c.fadeOutMs, c.fadeOutCurve, false);

	if (r.width() < kFadeMinClipW)
		return;
	for (const FadeSide s : {FadeSide::In, FadeSide::Out}) {
		const QRect h = fadeHandleRect(track, clip, s);
		if (h.isNull())
			continue;
		const FadeHit me{track, clip, s};
		const bool hot = (fadeDrag_ == me) || (fadeHover_ == me);
		p.setPen(QPen(QColor(0x20, 0x20, 0x20), 1));
		p.setBrush(hot ? QColor(0xff, 0xff, 0xff) : line);
		AaOn aa(p);
		p.drawEllipse(hot ? h.adjusted(-1, -1, 1, 1) : h);
	}
}

void TimelineView::paintEvent(QPaintEvent *)
{
	// Measure the axis once for the whole paint instead of once per msToX call.
	const SpanGuard span(this);
	QPainter p(this);
	// Off by default; AaOn turns it on around the curved drawing. See above.
	p.setRenderHint(QPainter::Antialiasing, false);
	p.fillRect(rect(), cl_.timelineBg);

	clampView();
	viewTarget_ = viewStart_;
	ensureFonts();
	// Any edit can change the stack's height; catch the scrollbar up after this
	// paint rather than chase every path that adds, removes or resizes a lane.
	if (laneBar_ && (laneBar_->maximum() != maxLaneScroll() || laneBar_->isHidden() != (maxLaneScroll() == 0)))
		QTimer::singleShot(0, this, &TimelineView::syncLaneBar);

	const bool dragging = (mode_ == Mode::Move && dragMoved_) || fileDrag_;

	// Everything lane-bound is kept below the ruler: scrolled lanes slide under
	// it, headers included. The ruler and what follows it draw unclipped.
	p.setClipRect(QRect(0, contentRect().y(), width(), height() - contentRect().y()));

	// Lanes + headers.
	for (int i = 0; i < model_.tracks.size(); ++i) {
		const TlTrack &t = model_.tracks[i];
		const QRect lane = laneRect(i);
		p.setPen(Qt::NoPen);
		// Highlight the lane a dragged clip would land on.
		const bool dropHere = dragging && drop_.track == i;
		p.setBrush(dropHere ? QColor(cl_.accent.red(), cl_.accent.green(), cl_.accent.blue(), 40)
				    : ((i % 2) ? cl_.laneAlt : cl_.lane));
		p.drawRect(lane);
		if (t.locked) { // faint hatch so a locked lane reads as untouchable
			p.setBrush(QBrush(QColor(0xff, 0xff, 0xff, 10), Qt::BDiagPattern));
			p.drawRect(lane);
		}

		const QRect hdr = trackHeaderRect(i);
		p.setBrush(cl_.gutter);
		p.drawRect(hdr);
		// Colour chip down the left edge of the header.
		p.setBrush(t.color);
		p.drawRect(QRect(hdr.x(), hdr.y() + 1, 4, hdr.height() - 2));
		// The visible grip marks the header's drag-to-reorder area.
		p.setPen(QPen(cl_.caption, 2, Qt::SolidLine, Qt::RoundCap));
		for (int y = -4; y <= 4; y += 4) {
			p.drawPoint(hdr.x() + 9, hdr.y() + 10 + y);
			p.drawPoint(hdr.x() + 13, hdr.y() + 10 + y);
		}
		p.setPen(Qt::NoPen);
		// A selected header, so Ctrl+C has something visible to act on. Without
		// a mark, "copy the track" would be a shortcut whose target the user has
		// to remember rather than see.
		if (i == selHeaderTrack_) {
			p.setBrush(Qt::NoBrush);
			p.setPen(QPen(cl_.accent, 2));
			p.drawRect(hdr.adjusted(1, 1, -1, -1));
			p.setPen(Qt::NoPen);
		}

		const bool silent = TlTrack::kindHasSound(t.kind) && !model_.trackAudible(t);
		p.setPen((t.hidden || silent) ? cl_.caption : QColor(0xe8, 0xea, 0xed));
		p.setFont(hdrFont_);
		p.drawText(hdr.adjusted(20, 2, -4, 0), Qt::AlignTop | Qt::AlignLeft, t.name);
		// The lane's level, only when it is not unity: at 100% there is nothing
		// to say, and a header that always read "100%" would teach you to stop
		// looking at the corner where the one that matters appears.
		if (const QRect gr = headerGainRect(i); !gr.isEmpty() && gainPercent(t.gain) != 100) {
			p.setFont(toggleFont_);
			p.setPen(silent ? cl_.caption : cl_.accent);
			p.drawText(gr, Qt::AlignRight | Qt::AlignVCenter,
				   QStringLiteral("%1%").arg(gainPercent(t.gain)));
		}
		// An effect track acts DOWNWARDS, on the tracks under it. That is easy
		// to state and hard to remember, especially since index 0 is the top
		// lane — so the header says which way it points instead.
		if (t.kind == TlTrack::Kind::Effect) {
			const int as = 9;
			paintGlyph(p, Glyph::ArrowDown,
				   QRectF(hdr.right() - as - 6, hdr.center().y() - as / 2.0, as, as),
				   t.hidden ? cl_.caption : cl_.effectClip);
		}

		// Lock / hide / mute toggles (hidden while dragging to cut clutter).
		if (!dragging) {
			p.setFont(toggleFont_);
			auto drawToggle = [&](HeaderHit which, const QString &glyph, bool on) {
				const QRect r = headerToggleRect(i, which);
				if (r.isEmpty())
					return;
				p.setPen(Qt::NoPen);
				p.setBrush(on ? cl_.accent : QColor(0x2b, 0x2f, 0x36));
				{
					AaOn aa(p);
					p.drawRoundedRect(r, 3, 3);
				}
				p.setPen(on ? QColor(0xff, 0xff, 0xff) : cl_.caption);
				p.drawText(r, Qt::AlignCenter, glyph);
			};
			drawToggle(HeaderHit::Lock, QStringLiteral("L"), t.locked);
			if (TlTrack::kindCanHide(t.kind))
				drawToggle(HeaderHit::Hide, QStringLiteral("H"), t.hidden);
			if (TlTrack::kindCanMute(t.kind))
				drawToggle(HeaderHit::Mute, QStringLiteral("M"), t.muted);
			if (TlTrack::kindHasSound(t.kind))
				drawToggle(HeaderHit::Solo, QStringLiteral("S"), t.solo);
		}

		// Clips are painted after the header, and a clip that starts before the
		// visible range has an x inside the gutter — so without this it draws
		// straight over the track's name and its L/H/M toggles.
		p.save();
		p.setClipRect(contentRect());
		for (int ci = 0; ci < t.clips.size(); ++ci)
			drawClip(p, i, ci, silent);
		drawSplitSeams(p, i);
		p.restore();

		// Overlaps last, over both clips: the band has to read as belonging to
		// neither of them.
		if (t.kind == TlTrack::Kind::Video) {
			const QVector<qint64> spans = t.overlapsBefore();
			for (int ci = 0; ci < t.clips.size(); ++ci)
				if (spans[ci] > 0 && t.clips[ci].transition.enabled)
					drawTransition(p, i, ci, spans[ci]);
		}
	}

	// While an effect track is selected, wash the lanes it covers. Saying
	// "grades every track below" is one thing; showing which ones is another,
	// and it settles the question the moment you move the track.
	if (selTrack_ >= 0 && selTrack_ < model_.tracks.size() &&
	    model_.tracks[selTrack_].kind == TlTrack::Kind::Effect &&
	    !model_.tracks[selTrack_].hidden) {
		p.save();
		p.setClipRect(contentRect());
		p.setPen(Qt::NoPen);
		QColor wash = cl_.effectClip;
		wash.setAlpha(26);
		for (int i = selTrack_ + 1; i < model_.tracks.size(); ++i) {
			// It grades the picture only; audio below it is untouched.
			if (!TimelineModel::isPictureKind(model_.tracks[i].kind))
				continue;
			p.setBrush(wash);
			p.drawRect(laneRect(i));
		}
		p.restore();
	}

	// "The lane will land here" indicator for a header being dragged: a line
	// across gutter AND lanes at the slot, so it reads as a place in the stack
	// and not as something happening to a clip. Nothing is drawn when the slot
	// is where the lane already is; the drop would be a no-op and the line
	// would promise a move that is not going to happen.
	if (mode_ == Mode::TrackDrag && dragMoved_ && trackDropAt_ >= 0 &&
	    trackDropAt_ != trackDragFrom_ && trackDropAt_ != trackDragFrom_ + 1) {
		const int y = insertYFor(trackDropAt_);
		p.setPen(QPen(cl_.accent, 3));
		p.drawLine(lp_.margin, y, contentRect().right(), y);
		p.setPen(Qt::NoPen);
	}

	// "Release here to make a new track" indicator.
	if (dragging && drop_.newTrackAt >= 0) {
		const QRect c = contentRect();
		const int y = insertYFor(drop_.newTrackAt);
		p.setPen(QPen(cl_.accent, 3));
		p.drawLine(c.x(), y, c.right(), y);
		p.setPen(Qt::NoPen);
		p.setBrush(cl_.accent);
		const QRect tag(c.x() + 6, y - 9, 104, 18);
		{
			AaOn aa(p);
			p.drawRoundedRect(tag, 3, 3);
		}
		QFont tf = p.font();
		tf.setPixelSize(10);
		tf.setBold(true);
		p.setFont(tf);
		p.setPen(QColor(0xff, 0xff, 0xff));
		p.drawText(tag, Qt::AlignCenter, QStringLiteral("+ New track here"));
	}

	// Magnet guide: while a drag is being held on a snap candidate, show the
	// line it is stuck to. Without it the magnet is invisible — the clip just
	// refuses to follow the cursor for a few pixels and reads as lag.
	// (`dragging` above is move-only; a trim gets the guide too.)
	if (dragMoved_ && snapLineMs_ >= 0) {
		const int sx = msToX(snapLineMs_);
		const QRect c = contentRect();
		if (sx >= c.x() - 1 && sx <= c.right() + 1) {
			p.save();
			p.setClipRect(c);
			p.setPen(QPen(cl_.snapGuide, 1));
			p.drawLine(sx, c.y(), sx, c.bottom());
			// Two small nubs, so the line reads as a magnet rather than
			// as another playhead.
			p.setPen(Qt::NoPen);
			p.setBrush(cl_.snapGuide);
			p.drawRect(QRect(sx - 2, c.y(), 5, 3));
			p.drawRect(QRect(sx - 2, c.bottom() - 2, 5, 3));
			p.restore();
		}
	}

	if (model_.tracks.isEmpty()) {
		p.setPen(cl_.caption);
		p.drawText(contentRect(), Qt::AlignCenter,
			   QStringLiteral("Add a source to the timeline to start editing."));
	}

	p.setClipping(false);
	drawRuler(p);

	drawMarkers(p);

	// Mark the timeline position shown in the hover preview. Use a dashed amber
	// line to distinguish it from the playhead, where edits still land.
	if (hoverMs_ >= 0 && !dragging) {
		const int hx = msToX(hoverMs_);
		const QRect c = contentRect();
		if (hx >= c.x() - 1 && hx <= c.right() + 1) {
			QPen hp(cl_.hover, 1, Qt::DashLine);
			p.setPen(hp);
			p.drawLine(hx, lp_.margin, hx, height() - lp_.margin);

			const QString lab = timeTextCentis(hoverMs_);
			p.setFont(toggleFont_);
			const int tw = p.fontMetrics().horizontalAdvance(lab) + 8;
			// Flip the tag to the left near the right edge so it stays readable.
			const bool flip = hx + tw + 2 > c.right();
			const QRect tag(flip ? hx - tw - 2 : hx + 2, lp_.margin + 1, tw, 14);
			p.setPen(Qt::NoPen);
			p.setBrush(cl_.hover);
			{
				AaOn aa(p);
				p.drawRoundedRect(tag, 2, 2);
			}
			p.setPen(QColor(0x15, 0x17, 0x1a));
			p.drawText(tag, Qt::AlignCenter, lab);
		}
	}

	// Playhead across all lanes.
	// The selection box, under the playhead.
	if (mode_ == Mode::Marquee && marqueeRect_.width() + marqueeRect_.height() > 0) {
		const QRect box = marqueeRect_.intersected(rect());
		p.setPen(QPen(QColor(0x3d, 0xd6, 0x8c), 1));
		p.setBrush(QColor(0x3d, 0xd6, 0x8c, 40));
		p.drawRect(box.adjusted(0, 0, -1, -1));
	}

	if (playheadMs_ >= 0) {
		const int x = msToX(playheadMs_);
		if (x >= contentRect().x() - 1 && x <= contentRect().right() + 1) {
			p.setPen(QPen(cl_.playhead, 2));
			p.drawLine(x, lp_.margin, x, height() - lp_.margin);
		}
	}

	// Left gutter separator.
	p.setPen(cl_.border);
	p.drawLine(lp_.margin + gutterWidth(), lp_.margin, lp_.margin + gutterWidth(),
		   height() - lp_.margin);
}

// ---- interaction ------------------------------------------------------------

void TimelineView::mousePressEvent(QMouseEvent *e)
{
	// Extra button presses do not re-anchor a grab or interrupt a left edit.
	if (mode_ == Mode::Pan || (mode_ != Mode::None && e->button() == Qt::MiddleButton)) {
		e->accept();
		return;
	}
	cancelMarkerDrag();
	// Same reason as the hover pass: a press hit-tests several times over, and
	// all of it happens before anything in the model moves.
	const SpanGuard span(this);
	const QPoint pos = e->pos();
	setFocus();
	// The hover marker tracks the preview, which stops following the pointer the
	// moment a drag starts — leaving it drawn would point at nothing.
	//
	// And the hover is genuinely OVER: say so, the same as leaving the widget
	// does. Anything following the hovered frame rather than the playhead --
	// the preview, and the Inspector's read-only readout of it -- has to be
	// released here, or a press leaves it describing whichever frame the
	// pointer last crossed for as long as the drag lasts.
	const bool wasHovering = hoverMs_ >= 0;
	hoverMs_ = -1;
	if (wasHovering)
		emit hoverScrubEnded();

	// Grab before ruler/marker/header hit testing: navigation must not select
	// or edit whatever happens to be under the pointer. Middle also works over
	// the fixed headers; Alt+left keeps its existing content-area behavior.
	int altTrack = -1;
	const int altClip = clipAtPoint(pos, &altTrack);
	const bool altMember = e->button() == Qt::LeftButton && (e->modifiers() & Qt::AltModifier) &&
		altClip >= 0 && model_.tracks[altTrack].clips[altClip].group != 0;
	if (!altMember && canPanFrom(e) && (e->button() == Qt::MiddleButton || pos.x() >= contentRect().x())) {
		mode_ = Mode::Pan;
		panButton_ = e->button();
		panStartX_ = pos.x();
		panStartView_ = viewStart_;
		dragSpanMs_ = spanMs();
		panMsPerPixel_ = double(visibleMs()) / std::max(1, contentRect().width());
		if (anim_)
			anim_->stop();
		zoomTarget_ = zoom_;
		viewTarget_ = viewStart_;
		panCursor_ = cursor();
		panHadCursor_ = testAttribute(Qt::WA_SetCursor);
		setCursor(Qt::ClosedHandCursor);
		e->accept();
		return;
	}

	const bool ruler = pos.y() >= lp_.margin && pos.y() < lp_.margin + lp_.rulerH;
	if (ruler && e->button() == Qt::RightButton) {
		showMarkerMenu(pos, e->globalPosition().toPoint());
		return;
	}
	const MarkerHit marker = markerAt(pos);
	if (e->button() == Qt::LeftButton && marker.valid()) {
		selectedMarkerMs_ = marker.end ? -1 : marker.timeMs;
		selectedEndMarker_ = marker.end;
		markerDragFromMs_ = markerDragTimeMs_ = marker.timeMs;
		markerDragEnd_ = marker.end;
		pressPos_ = pos;
		dragMoved_ = false;
		dragSpanMs_ = spanMs();
		mode_ = Mode::MarkerDrag;
		if (anim_)
			anim_->stop();
		zoomTarget_ = zoom_;
		viewTarget_ = viewStart_;
		setCursor(Qt::ClosedHandCursor);
		playheadMs_ = marker.timeMs;
		emitScrubAt(playheadMs_);
		update();
		return;
	}
	selectedMarkerMs_ = -1;
	selectedEndMarker_ = false;
	if (e->button() == Qt::LeftButton && pos.x() < contentRect().x() &&
	    pos.y() >= markerBandRect().top() && pos.y() <= markerBandRect().bottom()) {
		addMarker(std::max<qint64>(0, playheadMs_));
		return;
	}

	// Ruler or gutter → scrub / nothing.
	if (e->button() == Qt::LeftButton && pos.y() < lp_.margin + lp_.rulerH && pos.x() >= contentRect().x()) {
		mode_ = Mode::Scrub;
		playheadMs_ = xToMs(pos.x());
		emitScrubAt(playheadMs_);
		update();
		return;
	}
	// ---- Track header (gutter): toggles + track menu ----
	if (pos.x() < contentRect().x()) {
		const int hTrack = laneAtY(pos.y());
		if (hTrack < 0)
			return;
		if (e->button() == Qt::RightButton) {
			showTrackMenu(hTrack, e->globalPosition().toPoint(), playheadMs_);
			return;
		}
		if (e->button() != Qt::LeftButton)
			return;
		TlTrack &ht = model_.tracks[hTrack];
		switch (headerHitAt(hTrack, pos)) {
		case HeaderHit::Lock:
			ht.autoLane = false; // touched: it is the user's lane now
			ht.locked = !ht.locked;
			break;
		case HeaderHit::Hide:
			ht.autoLane = false;
			ht.hidden = !ht.hidden;
			break;
		case HeaderHit::Mute:
			ht.autoLane = false;
			ht.muted = !ht.muted;
			break;
		case HeaderHit::Solo:
			ht.autoLane = false;
			ht.solo = !ht.solo;
			break;
		case HeaderHit::None:
			// The header itself, away from the toggles: select the TRACK. That
			// is what gives Ctrl+C a whole track to copy, and it clears the clip
			// selection so the shortcut is never ambiguous about which of the
			// two it means -- one selection is live at a time, and you can see
			// which.
			selHeaderTrack_ = hTrack;
			selTrack_ = selClip_ = -1;
			selTransition_ = false;
			extraSel_.clear();
			emit selectionChanged(-1, -1);
			// ...and arm a reorder: if the pointer now travels up or down with
			// the button held, the lane goes with it. A plain click stays a
			// plain click (see mouseMoveEvent's threshold).
			mode_ = Mode::TrackDrag;
			trackDragFrom_ = hTrack;
			trackDropAt_ = -1;
			pressPos_ = pos;
			dragMoved_ = false;
			update();
			return;
		}
		update();
		commitEdit(); // repaints the preview + records an undo step
		return;
	}

	// Anything in the lanes is a clip gesture, so the header selection lets go.
	selHeaderTrack_ = -1;

	int track = -1;
	const int clip = clipAtPoint(pos, &track);

	if (e->button() == Qt::RightButton) {
		if (const KeyHit kh = keyPipAt(pos); kh.valid()) {
			showKeyMenu(kh, e->globalPosition().toPoint());
			return;
		}
		if (clip >= 0) {
			// Make the clicked member primary without dropping the old primary
			// from a multi-selection. A click outside it starts a new selection.
			if (isSelected(track, clip)) {
				const auto members = selectedPairs(false).contains({track, clip})
					? QVector<QPair<int, int>>() : model_.relatedClips({{track, clip}});
				if (selTrack_ >= 0 && selClip_ >= 0 && (selTrack_ != track || selClip_ != clip) &&
				    !members.contains({selTrack_, selClip_}))
					extraSel_.insert({selTrack_, selClip_});
				for (const auto &p : members)
					extraSel_.remove(p);
				extraSel_.remove({track, clip});
			} else {
				extraSel_.clear();
				individualSelection_ = false;
			}
			selTrack_ = track;
			selClip_ = clip;
			selTransition_ = false;
			emit selectionChanged(selTrack_, selClip_);
			update();
			showClipMenu(track, clip, e->globalPosition().toPoint(), xToMs(pos.x()));
		} else if (track >= 0) {
			// Empty space on a lane used to do nothing on right-click. The
			// track's menu is what you want there -- and on an effect track
			// it is how you add an effect where you clicked.
			showTrackMenu(track, e->globalPosition().toPoint(), xToMs(pos.x()));
		}
		return;
	}
	if (e->button() != Qt::LeftButton)
		return;

	if (clip >= 0 && (e->modifiers() & Qt::ControlModifier) && !(e->modifiers() & Qt::ShiftModifier)) {
		const bool remove = isSelected(track, clip);
		const auto members = model_.relatedClips({{track, clip}});
		QVector<QPair<int, int>> explicitClips = selectedPairs(false);
		if (remove) {
			for (const auto &p : members) explicitClips.removeAll(p);
		} else {
			explicitClips.prepend({track, clip});
		}
		individualSelection_ = false;
		selTransition_ = false;
		extraSel_.clear();
		selTrack_ = selClip_ = -1;
		for (const auto &p : explicitClips) {
			if (selTrack_ < 0) { selTrack_ = p.first; selClip_ = p.second; }
			else extraSel_.insert(p);
		}
		mode_ = Mode::None;
		emit selectionChanged(selTrack_, selClip_);
		update();
		return;
	}
	if (clip >= 0 && favoriteRect(track, clip).contains(pos) && !altMember) {
		clickSparkStar(track, clip);
		return;
	}
	if (clip >= 0)
		individualSelection_ = altMember;

	// Shift+drag draws a selection box. Anywhere in the tracks -- over a clip
	// too, which then neither moves nor trims -- so the gesture is the same
	// wherever it starts. Ctrl as well adds to what was already selected.
	if (e->modifiers() & Qt::ShiftModifier) {
		individualSelection_ = false;
		mode_ = Mode::Marquee;
		marqueeStart_ = pos;
		marqueeRect_ = QRect(pos, QSize(0, 0));
		marqueeAdd_ = e->modifiers() & Qt::ControlModifier;
		marqueeBase_.clear();
		marqueeBaseTrack_ = marqueeBaseClip_ = -1;
		if (marqueeAdd_ && !selTransition_) {
			marqueeBase_ = extraSel_;
			marqueeBaseTrack_ = selTrack_;
			marqueeBaseClip_ = selClip_;
		}
		selTransition_ = false;
		setCursor(Qt::CrossCursor);
		applyMarquee(); // an empty box: the base, or nothing
		update();
		return;
	}

	// An overlap belongs to neither clip: clicking it selects the TRANSITION.
	// Ctrl-click still falls through to the clips, so a group selection can
	// still be built across an overlap.
	if (!altMember && !(e->modifiers() & Qt::ControlModifier)) {
		int trTrack = -1;
		const int trIncoming = transitionAtPoint(pos, &trTrack);
		if (trIncoming >= 0) {
			selTrack_ = trTrack;
			selClip_ = trIncoming;
			selTransition_ = true;
			extraSel_.clear();
			mode_ = Mode::None;
			emit selectionChanged(selTrack_, selClip_);
			emitScrubAt(xToMs(pos.x()));
			update();
			return;
		}
	}

	// A keyframe pip wins over the clip under it, for the same reason a fade
	// grip does: it is drawn inside the clip, and without this the only thing
	// the top edge could do was start a trim.
	if (const KeyHit kh = keyPipAt(pos); kh.valid() && !model_.tracks[kh.track].locked) {
		keyDrag_ = kh;
		keyDragFrom_ = kh.tMs;
		mode_ = Mode::KeyDrag;
		pressPos_ = pos;
		dragMoved_ = false;
		snapLineMs_ = -1;
		dragTrack_ = kh.track;
		dragClip_ = kh.clip;
		// Selecting the clip too: the Inspector is where the key's VALUES are,
		// and grabbing a key without its clip selected shows you a moving
		// diamond and no numbers.
		if (!isSelected(kh.track, kh.clip)) {
			extraSel_.clear();
			selTrack_ = kh.track;
			selClip_ = kh.clip;
			emit selectionChanged(selTrack_, selClip_);
		}
		update();
		return;
	}

	// The volume line, checked after the pips and the fade grips (which live in
	// the top band and would otherwise be shadowed by a level near maximum) and
	// before the clip body, which would take the drag as a move.
	if (const VolHit vh = volumeLineAt(pos); vh.valid()) {
		volDrag_ = vh;
		volDragFrom_ = model_.tracks[vh.track].clips[vh.clip].volume;
		volDragFromY_ = pos.y();
		mode_ = Mode::Volume;
		pressPos_ = pos;
		dragMoved_ = false;
		dragTrack_ = vh.track;
		dragClip_ = vh.clip;
		if (!isSelected(vh.track, vh.clip)) {
			extraSel_.clear();
			selTrack_ = vh.track;
			selClip_ = vh.clip;
			emit selectionChanged(selTrack_, selClip_);
		}
		update();
		return;
	}

	// A fade grip wins over the clip under it — it sits inside the clip, and
	// the top corners are also where a trim would otherwise start.
	if (const FadeHit fh = fadeHandleAt(pos); fh.valid()) {
		fadeDrag_ = fh;
		mode_ = Mode::Fade;
		pressPos_ = pos;
		dragMoved_ = false;
		dragTrack_ = fh.track;
		dragClip_ = fh.clip;
		selTrack_ = fh.track;
		selClip_ = fh.clip;
		extraSel_.clear();
		emit selectionChanged(selTrack_, selClip_);
		update();
		return;
	}

	selTransition_ = false; // anything else selects a clip, not a transition

	if (clip < 0) {
		// Empty area: move the playhead + scrub.
		mode_ = Mode::Scrub;
		playheadMs_ = xToMs(pos.x());
		extraSel_.clear();
		if (selTrack_ != -1 || selClip_ != -1) {
			selTrack_ = selClip_ = -1;
			emit selectionChanged(-1, -1);
		}
		emitScrubAt(playheadMs_);
		update();
		return;
	}

	// A plain click on something already selected keeps the group, so a
	// multi-selection can be dragged; otherwise it replaces the selection.
	if (altMember || !isSelected(track, clip)) {
		extraSel_.clear();
	} else if (track != selTrack_ || clip != selClip_) {
		// Grabbing a member that is not the primary: the old primary joins
		// the extras rather than falling out of the group. It used to be
		// dropped here, so a two-clip selection dragged by its second clip
		// moved one clip.
		const bool explicitMember = selectedPairs(false).contains({track, clip});
		const auto members = explicitMember ? QVector<QPair<int, int>>() : model_.relatedClips({{track, clip}});
		if (selTrack_ >= 0 && selClip_ >= 0 && !members.contains({selTrack_, selClip_}))
			extraSel_.insert({selTrack_, selClip_});
		// Promoting an implicit group member changes the explicit target,
		// without turning the group's previous representative into an edit target.
		for (const auto &p : members)
			extraSel_.remove(p);
		extraSel_.remove({track, clip});
	}
	selTrack_ = track;
	selClip_ = clip;
	emit selectionChanged(selTrack_, selClip_);
	// A locked track still selects (so you can inspect it) but never edits.
	if (model_.tracks[track].locked) {
		mode_ = Mode::None;
		emitScrubAt(xToMs(pos.x()));
		update();
		return;
	}
	pressPos_ = pos;
	dragMoved_ = false;
	snapLineMs_ = -1;
	dragTrack_ = track;
	dragClip_ = clip;
	dragOrig_ = model_.tracks[track].clips[clip];
	const QRect r = clipRect(track, clip);
	dragSrcPerPx_ = double(dragOrig_.srcLenMs()) / double(std::max(1, r.width()));
	dragGrabOffsetMs_ = xToMs(pos.x()) - dragOrig_.outStartMs;
	if (dragOrig_.isRandomClip()) {
		const clip_variations::Room room =
			clip_variations::roomOfOthers(dragOrig_, [this](int id) { return srcThumbDur_.value(id, 0); });
		dragRoomHeadMs_ = room.headMs;
		dragRoomTailMs_ = room.tailMs;
	}
	// A group drag moves everything by the same amount, so each member's
	// starting position has to be remembered before the first delta is applied.
	dragStarts_.clear();
	for (const auto &sp : selectedPairs())
		dragStarts_.insert(sp, model_.tracks[sp.first].clips[sp.second].outStartMs);
	// The axis stops moving for the length of this drag. Every pixel position
	// on this widget is derived from the project's TOTAL span (duration + a
	// tail), so dragging a clip past the current end grows the span and rescales
	// everything -- the ruler, the other clips, and the clip in your hand, which
	// then no longer keeps up with the pointer. It reads as the timeline zooming
	// itself while you work.
	//
	// Frozen at the value it had when the drag began, and released on the way
	// out, so the one rescale that does happen happens once, after the drop,
	// when the project really has got longer.
	dragSpanMs_ = spanMs();

	const int edge = std::min(8, r.width() / 3);
	if (pos.x() - r.left() <= edge)
		mode_ = Mode::ResizeLeft;
	else if (r.right() - pos.x() <= edge)
		mode_ = Mode::ResizeRight;
	else
		mode_ = Mode::Move;
	emitScrubAt(xToMs(pos.x()));
	update();
}

int closeTrackGaps(TlTrack &t, bool removeTransitions)
{
	const int n = t.clips.size();
	if (n < 2)
		return 0;
	// The order on screen, not the order in the vector: a clip dragged to the
	// front of a lane stays at the back of the list.
	QVector<int> order(n);
	for (int i = 0; i < n; ++i)
		order[i] = i;
	std::stable_sort(order.begin(), order.end(), [&t](int a, int b) {
		return t.clips[a].outStartMs < t.clips[b].outStartMs;
	});
	// Every clip first moves left by however much the gaps before it closed
	// (`shift`), so a clip overlapping its neighbour (a transition) travels
	// with it and keeps the overlap. To remove transitions too, place every
	// clip directly at the end of the previous one.
	int moved = 0;
	qint64 shift = 0;
	qint64 end = t.clips[order[0]].outEndMs(); // the first clip stays put
	for (int k = 1; k < n; ++k) {
		TlClip &c = t.clips[order[k]];
		qint64 start = removeTransitions ? end : c.outStartMs - shift;
		if (start > end) { // a gap: close it
			shift += start - end;
			start = end;
		}
		if (start != c.outStartMs) {
			c.outStartMs = start;
			++moved;
		}
		end = std::max(end, c.outEndMs());
	}
	return moved;
}

TlSelection TimelineView::selectionState() const
{
	TlSelection s;
	s.track = selTrack_;
	s.clip = selClip_;
	s.transition = selTransition_;
	s.individual = individualSelection_;
	for (const auto &p : extraSel_)
		s.extras.push_back(p);
	std::sort(s.extras.begin(), s.extras.end());
	return s;
}

void TimelineView::setSelectionState(const TlSelection &s)
{
	selHeaderTrack_ = -1;
	selectedMarkerMs_ = -1;
	selectedEndMarker_ = false;
	const auto valid = [this](int t, int c) {
		return t >= 0 && t < model_.tracks.size() && c >= 0 && c < model_.tracks[t].clips.size();
	};
	selTrack_ = valid(s.track, s.clip) ? s.track : -1;
	selClip_ = selTrack_ >= 0 ? s.clip : -1;
	selTransition_ = selTrack_ >= 0 && s.transition;
	individualSelection_ = s.individual;
	extraSel_.clear();
	for (const auto &p : s.extras)
		if (valid(p.first, p.second))
			extraSel_.insert(p);
	emit selectionChanged(selTrack_, selClip_);
	update();
}

int TimelineView::forceRipple(int track, bool removeTransitions)
{
	if (track < 0 || track >= model_.tracks.size() || model_.tracks[track].locked)
		return 0;
	TlTrack &t = model_.tracks[track];
	if (removeTransitions && t.kind != TlTrack::Kind::Video)
		return 0;
	const int moved = closeTrackGaps(t, removeTransitions);
	if (moved == 0)
		return 0;
	const bool selectedTransitionRemoved = removeTransitions && selTransition_ && selTrack_ == track;
	if (selectedTransitionRemoved)
		selTransition_ = false;
	clampView();
	updateGeometry();
	update();
	commitEdit(); // one undo step for the whole track
	if (selectedTransitionRemoved)
		emit selectionChanged(selTrack_, selClip_);
	return moved;
}

QVector<QPair<int, int>> TimelineView::clipsTouching(const QRect &box) const
{
	QVector<QPair<int, int>> out;
	for (int ti = 0; ti < model_.tracks.size(); ++ti) {
		const TlTrack &t = model_.tracks[ti];
		// A locked track is not edited, and a hidden one is not seen: neither
		// should be swept into a group about to be moved or deleted.
		if (t.locked || t.hidden)
			continue;
		for (int ci = 0; ci < t.clips.size(); ++ci)
			if (clipRect(ti, ci).intersects(box))
				out.push_back({ti, ci});
	}
	return out;
}

void TimelineView::applyMarquee()
{
	// Touching the box is enough (a thin box across a lane takes everything it
	// crosses), and a zero-size box -- the press itself -- touches nothing, so
	// a Shift+click on empty space clears the selection.
	const QVector<QPair<int, int>> hit =
		marqueeRect_.width() > 0 || marqueeRect_.height() > 0 ? clipsTouching(marqueeRect_)
								     : QVector<QPair<int, int>>();
	QSet<QPair<int, int>> all = marqueeBase_;
	if (marqueeBaseTrack_ >= 0)
		all.insert({marqueeBaseTrack_, marqueeBaseClip_});
	for (const auto &h : hit)
		all.insert(h);

	// The primary is the first clip the box touched (top track, then left),
	// or what it was when adding to a selection the box has not reached yet.
	int primT = -1, primC = -1;
	if (!hit.isEmpty()) {
		primT = hit.first().first;
		primC = hit.first().second;
	} else if (marqueeBaseTrack_ >= 0) {
		primT = marqueeBaseTrack_;
		primC = marqueeBaseClip_;
	}
	QSet<QPair<int, int>> extras = all;
	if (primT >= 0)
		extras.remove({primT, primC});
	if (primT == selTrack_ && primC == selClip_ && extras == extraSel_)
		return; // the box grew, but over nothing new: no churn downstream
	selTrack_ = primT;
	selClip_ = primC;
	extraSel_ = extras;
	emit selectionChanged(selTrack_, selClip_);
}

void TimelineView::mouseMoveEvent(QMouseEvent *e)
{
	const QPoint pos = e->pos();
	if (mode_ == Mode::MarkerDrag) {
		if (!(e->buttons() & Qt::LeftButton))
			return;
		if (!dragMoved_ && std::abs(pos.x() - pressPos_.x()) < 4)
			return;
		dragMoved_ = true;
		// Use the pointer delta, rather than a clamped absolute position. The
		// End label sits left of its anchor and must still reach time zero when
		// it is grabbed by its middle and dragged into the gutter.
		const qint64 delta = qint64(std::llround(double(pos.x() - pressPos_.x()) *
						      double(visibleMs()) / std::max(1, contentRect().width())));
		qint64 at = std::clamp<qint64>(markerDragFromMs_ + delta, markerDragEnd_ ? 1 : 0, spanMs());
		bool hit = false;
		if (!(e->modifiers() & Qt::AltModifier))
			at = snap(at, -1, -1, &hit);
		markerDragTimeMs_ = std::max<qint64>(markerDragEnd_ ? 1 : 0, at);
		snapLineMs_ = hit ? markerDragTimeMs_ : -1;
		playheadMs_ = markerDragTimeMs_;
		emitScrubAt(playheadMs_);
		update();
		return;
	}

	if (mode_ == Mode::Pan) {
		if (!(e->buttons() & panButton_)) {
			finishPan();
			e->accept();
			return;
		}
		// Against the pose at the press, so the grabbed instant stays under the
		// pointer for the whole gesture however far it travels. Note the sign:
		// dragging RIGHT shows earlier material, the way a hand on a map does.
		viewStart_ = panStartView_ - qint64(std::llround((pos.x() - panStartX_) * panMsPerPixel_));
		clampView();
		viewTarget_ = viewStart_;
		update();
		notifyView();
		e->accept();
		return;
	}
	if (mode_ == Mode::Scrub) {
		playheadMs_ = xToMs(pos.x());
		emitScrubAt(playheadMs_);
		update();
		return;
	}
	if (mode_ == Mode::Marquee) {
		marqueeRect_ = QRect(marqueeStart_, pos).normalized();
		applyMarquee();
		update();
		return;
	}

	if (mode_ == Mode::TrackDrag && (e->buttons() & Qt::LeftButton)) {
		// A few pixels of slack, so selecting a header with a slightly unsteady
		// hand does not start moving the lane.
		if (!dragMoved_ && qAbs(pos.y() - pressPos_.y()) > 4) {
			dragMoved_ = true;
			setCursor(Qt::ClosedHandCursor);
		}
		if (dragMoved_) {
			trackDropAt_ = trackInsertAtY(trackDragFrom_, pos.y());
			update();
		}
		return;
	}

	if (mode_ == Mode::KeyDrag && keyDrag_.valid() && (e->buttons() & Qt::LeftButton)) {
		if (!dragMoved_ && (pos - pressPos_).manhattanLength() > 3)
			dragMoved_ = true;
		if (!dragMoved_)
			return;
		if (keyDrag_.track >= model_.tracks.size() ||
		    keyDrag_.clip >= model_.tracks[keyDrag_.track].clips.size())
			return;
		TlClip &c = model_.tracks[keyDrag_.track].clips[keyDrag_.clip];
		// The magnet works in OUTPUT time, where the markers, the playhead and
		// every other clip's edges are; the key is stored clip-relative, so the
		// conversion happens here rather than in three places inside snap().
		const bool fine = e->modifiers() & Qt::ShiftModifier;
		bool hit = false;
		qint64 wantOut = xToMs(pos.x());
		if (!fine)
			wantOut = snap(wantOut, -1, -1, &hit);
		const qint64 want = std::clamp<qint64>(wantOut - c.outStartMs, 0, c.outDurationMs());
		if (retimeClipKeys(c, keyDrag_.tMs, want)) {
			keyDrag_.tMs = want;
			snapLineMs_ = hit ? c.outStartMs + want : -1;
			// Live, like a fade drag: the preview and the Inspector's key list
			// follow the diamond instead of jumping when it is dropped.
			emit clipsChanged();
			emit selectionChanged(keyDrag_.track, keyDrag_.clip);
		}
		QToolTip::showText(e->globalPosition().toPoint(),
				   QStringLiteral("%1 s").arg(keyDrag_.tMs / 1000.0, 0, 'f', 2), this);
		update();
		return;
	}

	if (mode_ == Mode::Volume && volDrag_.valid() && (e->buttons() & Qt::LeftButton)) {
		dragMoved_ = true;
		if (volDrag_.track >= model_.tracks.size() ||
		    volDrag_.clip >= model_.tracks[volDrag_.track].clips.size())
			return;
		TlClip &c = model_.tracks[volDrag_.track].clips[volDrag_.clip];
		const bool fine = e->modifiers() & Qt::ShiftModifier;
		c.volume = volumeForDrag(volDrag_.track, volDrag_.clip, volDragFromY_, volDragFrom_,
					 pos.y(), fine);
		QToolTip::showText(e->globalPosition().toPoint(),
				   QStringLiteral("%1×").arg(c.volume, 0, 'f', 2), this);
		update();
		// Live, like a fade drag: the Inspector's slider follows the line, and
		// clipsChanged is what tells the window to rebuild the audio mix -- so
		// what you hear follows it too, while you are still dragging.
		emit clipsChanged();
		emit selectionChanged(volDrag_.track, volDrag_.clip);
		return;
	}

	if (mode_ == Mode::Fade && fadeDrag_.valid() && (e->buttons() & Qt::LeftButton)) {
		dragMoved_ = true;
		TlTrack &t = model_.tracks[fadeDrag_.track];
		if (fadeDrag_.clip < t.clips.size()) {
			TlClip &c = t.clips[fadeDrag_.clip];
			const QRect r = clipRect(fadeDrag_.track, fadeDrag_.clip);
			const bool fine = e->modifiers() & Qt::ShiftModifier;
			const int ms = fadeMsForX(c, r, pos.x(), fadeDrag_.side, fine);
			if (fadeDrag_.side == FadeSide::In)
				c.fadeInMs = ms;
			else
				c.fadeOutMs = ms;
			QToolTip::showText(e->globalPosition().toPoint(),
					   QStringLiteral("%1 s").arg(ms / 1000.0, 0, 'f', 2), this);
			update();
			// The Inspector's fade fields follow the drag.
			emit selectionChanged(fadeDrag_.track, fadeDrag_.clip);
		}
		return;
	}

	if (mode_ != Mode::None && dragTrack_ >= 0 && (e->buttons() & Qt::LeftButton)) {
		if (!dragMoved_ && (pos - pressPos_).manhattanLength() > 4)
			dragMoved_ = true;
		if (!dragMoved_)
			return;
		TlClip &c = model_.tracks[dragTrack_].clips[dragClip_];

		if (mode_ == Mode::Move) {
			qint64 ns = std::max<qint64>(0, xToMs(pos.x()) - dragGrabOffsetMs_);
			const qint64 dur = c.outDurationMs();
			// Try both edges and take whichever actually caught something.
			//
			// Comparing the two distances alone does NOT work: when an edge
			// finds nothing, snap() hands back the position unchanged, i.e. a
			// distance of zero -- which beats every real candidate. That is why
			// dragging a clip's START up against another clip's END did nothing
			// unless its far edge happened to find a candidate too.
			bool hitStart = false, hitEnd = false;
			const qint64 snapStart = snap(ns, dragTrack_, dragClip_, &hitStart);
			const qint64 snapEnd = snap(ns + dur, dragTrack_, dragClip_, &hitEnd) - dur;
			bool useEnd = false, hit = hitStart || hitEnd;
			if (hitStart && hitEnd)
				useEnd = std::llabs(snapEnd - ns) < std::llabs(snapStart - ns);
			else if (hitEnd)
				useEnd = true;
			if (hit)
				ns = useEnd ? snapEnd : snapStart;
			qint64 earliest = dragOrig_.outStartMs;
			bool persistent = false;
			for (auto it = dragStarts_.constBegin(); it != dragStarts_.constEnd(); ++it) {
				const TlTrack &t = model_.tracks[it.key().first];
				if (t.locked) return;
				earliest = std::min(earliest, it.value());
				persistent |= !individualSelection_ && t.clips[it.key().second].group != 0;
			}
			const qint64 delta = std::max(ns - dragOrig_.outStartMs, -earliest);
			for (auto it = dragStarts_.constBegin(); it != dragStarts_.constEnd(); ++it)
				model_.tracks[it.key().first].clips[it.key().second].outStartMs = it.value() + delta;
			snapLineMs_ = hit && c.outStartMs == ns ? (useEnd ? ns + dur : ns) : -1;
			drop_ = persistent ? DropTarget() : dropTargetAt(pos.y(), model_.tracks[dragTrack_].kind);
			emitScrubAt(c.outStartMs);
			setCursor(Qt::ClosedHandCursor);
		} else if (mode_ == Mode::ResizeLeft) {
			const double sp = c.speed > 0.01 ? c.speed : 1.0;
			qint64 dMs = qint64(std::llround((pos.x() - pressPos_.x()) * dragSrcPerPx_));
			// The magnet works on the edge the user can see, so snap in OUTPUT
			// time and convert the result back into the source delta.
			bool hit = false;
			const qint64 wantOut =
				dragOrig_.outStartMs + qint64(std::llround(double(dMs) / sp));
			const qint64 snapped = snap(wantOut, dragTrack_, dragClip_, &hit);
			if (hit)
				dMs = qint64(std::llround(double(snapped - dragOrig_.outStartMs) * sp));
			// Move left edge in source-time; keep right (source end) fixed.
			qint64 newSrcStart = std::clamp<qint64>(dragOrig_.srcStartMs + dMs, 0,
								dragOrig_.srcEndMs - kMinClipMs);
			// A Random clip's head is every choice's head: it can only grow
			// back as far as the choice with the least footage before it.
			if (dragOrig_.isRandomClip())
				newSrcStart = std::max(newSrcStart, dragOrig_.srcStartMs - dragRoomHeadMs_);
			const qint64 srcDelta = newSrcStart - dragOrig_.srcStartMs;
			const qint64 outDelta = qint64(std::llround(double(srcDelta) / sp));
			c.srcStartMs = newSrcStart;
			if (dragOrig_.isRandomClip()) { // trimmed the same way, every one of them
				c.clipOptions = dragOrig_.clipOptions;
				clip_variations::shiftOthers(c, srcDelta);
			}
			c.outStartMs = std::max<qint64>(0, dragOrig_.outStartMs + outDelta);
			// Clamping to the source bounds can pull the edge back off the
			// candidate — don't draw a guide the clip isn't actually on.
			snapLineMs_ = (hit && c.outStartMs == snapped) ? snapped : -1;
			c.clampFades(); // a shorter clip can't hold a longer fade
			emitScrubAt(c.outStartMs);
		} else if (mode_ == Mode::ResizeRight) {
			const double sp = c.speed > 0.01 ? c.speed : 1.0;
			qint64 dMs = qint64(std::llround((pos.x() - pressPos_.x()) * dragSrcPerPx_));
			bool hit = false;
			const qint64 wantOut =
				dragOrig_.outEndMs() + qint64(std::llround(double(dMs) / sp));
			const qint64 snapped = snap(wantOut, dragTrack_, dragClip_, &hit);
			if (hit)
				dMs = qint64(std::llround(double(snapped - dragOrig_.outEndMs()) * sp));
			// Media clips can't be trimmed past their source; text clips have
			// no source, so they stretch freely.
			const qint64 srcTotal =
				dragOrig_.freeDuration()
					? std::numeric_limits<qint64>::max() / 4
					: srcThumbDur_.value(dragOrig_.sourceId, dragOrig_.srcEndMs + (1 << 30));
			// A Random clip can only get as long as its shortest choice allows.
			const qint64 endMax = dragOrig_.isRandomClip()
						      ? std::min(srcTotal, dragOrig_.srcEndMs + dragRoomTailMs_)
						      : srcTotal;
			c.srcEndMs = std::clamp<qint64>(dragOrig_.srcEndMs + dMs, dragOrig_.srcStartMs + kMinClipMs,
							std::max(dragOrig_.srcStartMs + kMinClipMs, endMax));
			snapLineMs_ = (hit && c.outEndMs() == snapped) ? snapped : -1;
			c.clampFades();
			emitScrubAt(c.outEndMs());
		}
		update();
		return;
	}

	// Idle: cursor hint + hover preview.
	//
	// Everything below asks where things are on screen, and every one of those
	// questions used to recompute the timeline's total span by walking every
	// clip on every track. Held once here, the whole hover pass shares one
	// answer. Deliberately NOT held over the drag branches above: those change
	// the model as they go, and the span has to follow them.
	const SpanGuard hoverSpan(this);
	if (markerBandRect().contains(pos)) {
		const MarkerHit hit = markerAt(pos);
		setCursor(hit.valid() ? Qt::OpenHandCursor : Qt::CrossCursor);
		if (hoverMs_ >= 0) {
			hoverMs_ = -1;
			emit hoverScrubEnded();
			update();
		}
		const QString tip = hit.valid() ? hit.end
			? QStringLiteral("Video end · %1\nDrag to set where playback and full exports end. Right-click to reset.").arg(timeTextCentis(hit.timeMs))
			: QStringLiteral("%1 · %2\nDrag to move · double-click to rename · Delete to remove.").arg(markerLabel(hit.timeMs), timeTextCentis(hit.timeMs))
			: QStringLiteral("Double-click to add a marker. Right-click for markers and video end.");
		QToolTip::showText(e->globalPosition().toPoint(), wrappedToolTip(tip, this), this, markerBandRect());
		return;
	}
	// A fade grip lights up under the cursor, and claims the cursor shape from
	// the trim handle it overlaps.
	const FadeHit fh = fadeHandleAt(pos);
	if (!(fh == fadeHover_)) {
		fadeHover_ = fh;
		update();
	}
	int hoverTr = -1;
	const int hoverInc = transitionAtPoint(pos, &hoverTr);
	if (hoverTr != hoverTrTrack_ || hoverInc != hoverTrClip_) {
		hoverTrTrack_ = hoverInc >= 0 ? hoverTr : -1;
		hoverTrClip_ = hoverInc;
		update();
	}
	updateHoverSeam(pos);

	// A pip under the cursor claims the cursor shape too: it sits in the same
	// top band as the trim handle, and an arrow there promises a trim.
	const KeyHit kh = keyPipAt(pos);
	if (!(kh == keyHover_)) {
		keyHover_ = kh;
		update();
	}
	const VolHit vh = volumeLineAt(pos);
	if (!(vh == volHover_)) {
		volHover_ = vh;
		update();
	}

	int track = -1;
	const int clip = clipAtPoint(pos, &track);
	const QRect content = contentRect();
	if (pos.x() < content.x() && track >= 0 && headerHitAt(track, pos) == HeaderHit::None) {
		setCursor(Qt::OpenHandCursor);
		QToolTip::showText(e->globalPosition().toPoint(),
			QStringLiteral("Drag this track header up or down to reorder tracks in its group."), this);
	} else if (clip >= 0) {
		const QRect r = clipRect(track, clip);
		const int edge = std::min(8, r.width() / 3);
		if (vh.valid())
			setCursor(Qt::SizeVerCursor); // it moves up and down, not along
		else if (kh.valid())
			setCursor(Qt::SizeHorCursor);
		else if (fh.valid())
			setCursor(Qt::SizeHorCursor);
		else if (pos.x() - r.left() <= edge || r.right() - pos.x() <= edge)
			setCursor(Qt::SizeHorCursor);
		else
			setCursor(Qt::OpenHandCursor);
	} else {
		unsetCursor();
	}

	if (track >= 0 && content.contains(pos) && e->buttons() == Qt::NoButton) {
		const qint64 outMs = xToMs(pos.x());
		if (outMs != hoverMs_) {
			hoverMs_ = outMs;
			update();
			emit hoverScrub(outMs);
		}
	} else if (hoverMs_ >= 0) {
		hoverMs_ = -1;
		update();
		emit hoverScrubEnded();
	}
}

// Double-clicking a fade grip clears that fade — the quickest way back to no
// fade at all, and it matches how the other NLEs behave.
void TimelineView::mouseDoubleClickEvent(QMouseEvent *e)
{
	if (e->button() != Qt::LeftButton)
		return;
	if (markerBandRect().contains(e->pos())) {
		const MarkerHit hit = markerAt(e->pos());
		cancelMarkerDrag();
		if (hit.valid() && !hit.end)
			editMarkerName(hit.timeMs);
		else if (!hit.valid())
			addMarker(xToMs(e->pos().x()));
		e->accept();
		return;
	}
	const FadeHit fh = fadeHandleAt(e->pos());
	if (!fh.valid()) {
		QWidget::mouseDoubleClickEvent(e);
		return;
	}
	TlClip &c = model_.tracks[fh.track].clips[fh.clip];
	if (fh.side == FadeSide::In)
		c.fadeInMs = 0;
	else
		c.fadeOutMs = 0;
	// A double-click also delivers a press, which armed a fade drag; drop it so
	// the following release doesn't re-apply the length that was just cleared.
	mode_ = Mode::None;
	fadeDrag_ = FadeHit();
	dragTrack_ = dragClip_ = -1;
	dragMoved_ = false;
	update();
	emit selectionChanged(fh.track, fh.clip);
	commitEdit();
}

void TimelineView::finishPan()
{
	if (mode_ != Mode::Pan)
		return;
	mode_ = Mode::None;
	panButton_ = Qt::NoButton;
	dragSpanMs_ = -1;
	spanCache_ = -1;
	clampView();
	viewTarget_ = viewStart_;
	if (panHadCursor_)
		setCursor(panCursor_);
	else
		unsetCursor();
	update();
	notifyView();
}

bool TimelineView::event(QEvent *e)
{
	if (e->type() == QEvent::UngrabMouse || e->type() == QEvent::Hide ||
	    e->type() == QEvent::WindowDeactivate)
		finishPan();
	return QWidget::event(e);
}

void TimelineView::mouseReleaseEvent(QMouseEvent *e)
{
	if (mode_ == Mode::MarkerDrag && e->button() == Qt::LeftButton) {
		const qint64 from = markerDragFromMs_;
		const qint64 to = markerDragTimeMs_;
		const bool end = markerDragEnd_;
		const bool changed = dragMoved_ && to != from;
		cancelMarkerDrag();
		QToolTip::hideText();
		if (!changed)
			return;
		if (end) {
			setVideoEnd(to);
			return;
		}
		const int index = int(model_.markers.indexOf(from));
		if (index < 0 || model_.markers.contains(to)) {
			playheadMs_ = from;
			emitScrubAt(from);
			update();
			return;
		}
		const QString name = model_.markerLabels.take(from);
		model_.markers[index] = to;
		std::sort(model_.markers.begin(), model_.markers.end());
		if (!name.isEmpty())
			model_.markerLabels.insert(to, name);
		selectedMarkerMs_ = to;
		selectedEndMarker_ = false;
		spanCache_ = -1;
		clampView();
		update();
		notifyView();
		commitEdit();
		return;
	}
	// Before the left-button gate below: a pan is usually a MIDDLE-button drag,
	// and that gate would leave mode_ stuck at Pan forever -- after which every
	// mouse-move slides the view whether a button is down or not.
	// Whatever this release ends, the axis is free to follow the project again.
	// Cleared before every early return below, not after them: a drag that ends
	// through one of those paths would otherwise leave the timeline frozen at a
	// span it has outgrown.
	const auto releaseSpan = [this]() {
		if (dragSpanMs_ > 0) {
			dragSpanMs_ = -1;
			clampView(); // the span it was clamped against has just changed
		}
	};

	if (mode_ == Mode::Pan) {
		if (e->button() == panButton_ || !(e->buttons() & panButton_))
			finishPan();
		e->accept();
		return;
	}
	if (mode_ == Mode::Marquee) {
		// The selection is already what the box last touched; only the box
		// itself goes. Said once more now the box is gone, so whoever skipped
		// the in-between states (the undo history) takes this one.
		mode_ = Mode::None;
		marqueeRect_ = QRect();
		marqueeBase_.clear();
		unsetCursor();
		releaseSpan();
		update();
		emit selectionChanged(selTrack_, selClip_);
		return;
	}
	if (e->button() != Qt::LeftButton) {
		releaseSpan();
		return;
	}
	if (mode_ == Mode::Scrub) {
		mode_ = Mode::None;
		releaseSpan();
		return;
	}
	if (mode_ == Mode::TrackDrag) {
		const int from = trackDragFrom_;
		const int to = trackDropAt_;
		const bool moved = dragMoved_ && to >= 0;
		mode_ = Mode::None;
		trackDragFrom_ = trackDropAt_ = -1;
		dragMoved_ = false;
		unsetCursor();
		releaseSpan();
		update();
		if (moved)
			moveTrack(from, to); // commits on its own; a no-op when dropped where it was
		return;
	}
	if (mode_ == Mode::KeyDrag) {
		const bool moved = dragMoved_ && keyDrag_.tMs != keyDragFrom_;
		const KeyHit kh = keyDrag_;
		mode_ = Mode::None;
		keyDrag_ = KeyHit();
		keyDragFrom_ = -1;
		dragTrack_ = dragClip_ = -1;
		dragMoved_ = false;
		snapLineMs_ = -1;
		QToolTip::hideText();
		releaseSpan();
		update();
		if (moved) {
			commitEdit(); // one undo step for the whole drag
		} else if (kh.valid() && kh.track < model_.tracks.size() &&
			   kh.clip < model_.tracks[kh.track].clips.size()) {
			// A click that did not drag means "take me to this key" -- the
			// thing you always want before editing its values, and previously a
			// trip to the Inspector's Prev/Next buttons.
			playheadMs_ = model_.tracks[kh.track].clips[kh.clip].outStartMs + kh.tMs;
			emitScrubAt(playheadMs_);
			update();
		}
		return;
	}
	if (mode_ == Mode::Volume) {
		const bool changed = dragMoved_ && volDrag_.valid() &&
				     volDrag_.track < model_.tracks.size() &&
				     volDrag_.clip < model_.tracks[volDrag_.track].clips.size() &&
				     !qFuzzyCompare(model_.tracks[volDrag_.track].clips[volDrag_.clip].volume,
						    volDragFrom_);
		mode_ = Mode::None;
		volDrag_ = VolHit();
		volDragFrom_ = -1.0;
		dragTrack_ = dragClip_ = -1;
		dragMoved_ = false;
		QToolTip::hideText();
		releaseSpan();
		update();
		if (changed)
			commitEdit(); // one undo step for the whole drag
		return;
	}
	if (mode_ == Mode::Fade) {
		const bool changed = dragMoved_;
		mode_ = Mode::None;
		fadeDrag_ = FadeHit();
		dragTrack_ = dragClip_ = -1;
		dragMoved_ = false;
		QToolTip::hideText();
		releaseSpan();
		update();
		if (changed)
			commitEdit(); // repaint the preview + record one undo step
		return;
	}
	if (mode_ != Mode::None && dragTrack_ >= 0) {
		// Land the clip: on another same-kind lane, or on a NEW track created at
		// the insertion point the drop indicator was showing.
		if (mode_ == Mode::Move && dragMoved_) {
			const TlTrack::Kind kind = model_.tracks[dragTrack_].kind;
			int target = -1;
			if (drop_.newTrackAt >= 0) {
				const int at = drop_.newTrackAt;
				TlTrack nt;
				nt.kind = kind;
				nt.color = randomPastel();
				nt.autoLane = true;
				model_.tracks.insert(at, nt);
				if (dragTrack_ >= at)
					++dragTrack_; // the source lane shifted down
				target = at;
			} else if (drop_.track >= 0 && drop_.track != dragTrack_ &&
				   model_.tracks[drop_.track].kind == kind &&
				   !model_.tracks[drop_.track].locked) {
				target = drop_.track;
			}
			if (target >= 0) {
				TlClip moved = model_.tracks[dragTrack_].clips.takeAt(dragClip_);
				model_.tracks[target].clips.append(moved);
				selTrack_ = target;
				selClip_ = model_.tracks[target].clips.size() - 1;
				// Tidy up: if moving the clip emptied its old lane, drop that
				// lane — unless it's the last one of its kind, or a lane the
				// user made. Only a lane that appeared by itself (a drop
				// between two lanes) disappears by itself; one that was asked
				// for, named, locked or coloured stays, empty or not. Dragging
				// the one clip off a lane you set up as a parking space used to
				// delete the parking space.
				if (model_.tracks[dragTrack_].clips.isEmpty() &&
				    model_.tracks[dragTrack_].autoLane) {
					int ofKind = 0;
					for (const TlTrack &tr : model_.tracks)
						if (tr.kind == kind)
							++ofKind;
					if (ofKind > 1) {
						model_.tracks.remove(dragTrack_);
						if (selTrack_ > dragTrack_)
							--selTrack_;
					}
				}
				renumberTracks();
				emit selectionChanged(selTrack_, selClip_);
			}
		}
		const bool changed = dragMoved_;
		mode_ = Mode::None;
		dragTrack_ = dragClip_ = -1;
		dragMoved_ = false;
		drop_ = DropTarget();
		snapLineMs_ = -1;
		unsetCursor();
		// The drop is where the project's real length is allowed to reach the
		// axis again -- BEFORE clampView, which measures against it.
		releaseSpan();
		clampView();
		updateGeometry();
		update();
		if (changed)
			commitEdit();
	}
	// Nothing above ran (an unrecognised state, a stray release): the axis must
	// not stay frozen whatever happens, so this is the backstop.
	releaseSpan();
}

void TimelineView::wheelEvent(QWheelEvent *e)
{
	if (mode_ == Mode::MarkerDrag || mode_ == Mode::Pan) {
		e->accept();
		return;
	}
	const QPoint pos = e->position().toPoint();
	const QPoint ad = e->angleDelta();
	// Alt+wheel moves the lanes up and down when there are more than fit. Qt
	// turns Alt+wheel into a sideways delta on Windows and X11, so either axis.
	if ((e->modifiers() & Qt::AltModifier) && maxLaneScroll() > 0) {
		const int d = ad.y() != 0 ? ad.y() : ad.x();
		setLaneScroll(laneScroll() - int(std::lround(d / 120.0 * 40.0)));
		e->accept();
		return;
	}
	// Ctrl+wheel over a sound lane's header is its gain. Ctrl only: a plain
	// wheel over the gutter has to keep scrolling the view like anywhere else,
	// or the gutter becomes a strip you cannot scroll across.
	if (pos.x() < contentRect().x() && pos.y() >= lp_.margin + lp_.rulerH &&
	    (e->modifiers() & Qt::ControlModifier)) {
		const int track = laneAtY(pos.y());
		if (track >= 0 && TlTrack::kindHasSound(model_.tracks[track].kind) && ad.y() != 0) {
			const int step = (e->modifiers() & Qt::ShiftModifier) ? 1 : 5; // percent a notch
			const int notches = ad.y() > 0 ? 1 : -1;
			setTrackGain(track, (gainPercent(model_.tracks[track].gain) + notches * step) / 100.0);
			e->accept();
			return;
		}
	}
	if (!contentRect().contains(pos) && !(pos.y() < lp_.margin + lp_.rulerH)) {
		e->ignore();
		return;
	}
	const bool pan = (e->modifiers() & Qt::ShiftModifier) || qAbs(ad.x()) > qAbs(ad.y());
	const int delta = pan ? (ad.x() != 0 ? ad.x() : ad.y()) : ad.y();
	if (delta == 0)
		return;
	const double steps = delta / 120.0;
	if (!pan) {
		const QRect c = contentRect();
		zoomAnchorMs_ = xToMs(pos.x());
		zoomAnchorFrac_ = std::clamp(double(pos.x() - c.x()) / std::max(1, c.width()), 0.0, 1.0);
		zoomTarget_ = std::clamp(zoomTarget_ * std::pow(1.3, steps), 1.0, lp_.maxZoom);
		anim_->start();
	} else {
		viewTarget_ -= qint64(steps * visibleMs() * 0.15);
		viewTarget_ = std::clamp<qint64>(viewTarget_, 0, std::max<qint64>(0, spanMs() - visibleMs()));
		anim_->start();
	}
	e->accept();
}

void TimelineView::keyPressEvent(QKeyEvent *e)
{
	if (e->key() == Qt::Key_Escape && mode_ == Mode::MarkerDrag) {
		const qint64 original = markerDragFromMs_;
		cancelMarkerDrag();
		playheadMs_ = original;
		emitScrubAt(original);
		e->accept();
		return;
	}
	if (e->key() == Qt::Key_Delete || e->key() == Qt::Key_Backspace) {
		cancelMarkerDrag();
		if (selectedEndMarker_) {
			resetVideoEnd();
			return;
		}
		if (selectedMarkerMs_ >= 0) {
			removeMarker(selectedMarkerMs_);
			return;
		}
		deleteSelected();
		return;
	}
	QWidget::keyPressEvent(e);
}

void TimelineView::changeEvent(QEvent *e)
{
	// The cached fonts derive from the widget font, so a style or font change
	// has to invalidate them or the timeline keeps painting with the old ones.
	if (e->type() == QEvent::FontChange)
		fontsForPx_ = -1;
	QWidget::changeEvent(e);
}

void TimelineView::leaveEvent(QEvent *)
{
	const bool wasHovering = hoverMs_ >= 0;
	hoverMs_ = -1;
	hoverSeamTrack_ = -1;
	hoverSeamMs_ = -1;
	update(); // drop the hover marker and any lit seam
	// Only when the pointer really had the preview: leaving the view is also
	// what happens on the way to a menu or another panel, and re-rendering the
	// playhead frame every time the mouse crosses this edge is work for nothing.
	if (wasHovering)
		emit hoverScrubEnded();
}

// Every selected clip, primary included, as (track, clip).
int TimelineView::shuffleClips(const ShuffleOptions &opt, quint64 seed)
{
	// Which lanes take part.
	const QVector<QPair<int, int>> sel = selectedPairs(false);
	QVector<int> lanes;
	if (opt.selectedOnly) {
		for (const auto &p : sel)
			if (!lanes.contains(p.first))
				lanes.append(p.first);
	} else if (selTrack_ >= 0 && selTrack_ < model_.tracks.size()) {
		lanes.append(selTrack_);
	} else if (selHeaderTrack_ >= 0 && selHeaderTrack_ < model_.tracks.size()) {
		lanes.append(selHeaderTrack_);
	} else {
		for (int i = 0; i < model_.tracks.size(); ++i)
			if (model_.tracks[i].kind == TlTrack::Kind::Video)
				lanes.append(i);
	}

	// A 64-bit Mersenne twister seeded from the system source: std::shuffle
	// over it is uniform over the permutations, which QRandomGenerator's
	// bounded() in a hand-rolled loop would not guarantee, and a fresh seed
	// per call is what makes two presses two different edits.
	std::mt19937_64 rng(seed ? seed : QRandomGenerator::system()->generate64());

	int moved = 0;
	bool selectionMoved = false;
	for (int ti : lanes) {
		TlTrack &t = model_.tracks[ti];
		if (t.locked || t.clips.size() < 2)
			continue;
		// Slots: the clips by start time. `pos[i]` is clip i's slot.
		const int n = t.clips.size();
		QVector<int> bySlot(n);
		std::iota(bySlot.begin(), bySlot.end(), 0);
		std::stable_sort(bySlot.begin(), bySlot.end(), [&t](int a, int b) {
			return t.clips[a].outStartMs < t.clips[b].outStartMs;
		});
		QVector<int> pos(n);
		for (int k = 0; k < n; ++k)
			pos[bySlot[k]] = k;
		QVector<bool> selectedSlot(n, false);
		for (const auto &p : sel)
			if (p.first == ti)
				selectedSlot[pos[p.second]] = true;

		const QVector<int> order =
			shuffledOrder(movableSlots(n, opt, selectedSlot), opt, rng);
		const int d = displacedSlots(order);
		if (d == 0)
			continue;
		moved += d;

		QVector<TlClip> sorted(n);
		for (int k = 0; k < n; ++k)
			sorted[k] = t.clips[bySlot[k]];
		t.clips = applyOrder(sorted, order);
		// The clip that was at index i is now at the slot k with order[k] ==
		// pos[i]; the clips vector IS the slot order after applyOrder.
		QVector<int> newIndex(n, -1);
		for (int k = 0; k < n; ++k)
			newIndex[bySlot[order[k]]] = k;
		if (selTrack_ == ti && selClip_ >= 0 && selClip_ < n) {
			selClip_ = newIndex[selClip_];
			selectionMoved = true;
		}
		QSet<QPair<int, int>> extra;
		for (const auto &p : extraSel_) {
			if (p.first == ti && p.second >= 0 && p.second < n) {
				extra.insert({ti, newIndex[p.second]});
				selectionMoved = true;
			} else {
				extra.insert(p);
			}
		}
		extraSel_ = extra;
	}
	if (moved == 0)
		return 0;
	update();
	if (selectionMoved)
		emit selectionChanged(selTrack_, selClip_);
	commitEdit(); // one undo step for the whole shuffle
	return moved;
}

void TimelineView::toggleSelectionGroup()
{
	const auto selected = selectedPairs(false);
	if (selected.isEmpty() || selTransition_) return;
	const auto members = model_.relatedClips(selected);
	for (const auto &p : members)
		if (model_.tracks[p.first].locked) return;
	const int first = model_.tracks[selected[0].first].clips[selected[0].second].group;
	bool oneGroup = first != 0;
	for (const auto &p : selected)
		oneGroup &= model_.tracks[p.first].clips[p.second].group == first;
	if (oneGroup) {
		for (const auto &p : model_.groupedClips(first))
			model_.tracks[p.first].clips[p.second].group = 0;
	} else {
		if (members.size() < 2) return;
		const int group = model_.nextGroupId();
		for (const auto &p : members)
			model_.tracks[p.first].clips[p.second].group = group;
	}
	individualSelection_ = false;
	update();
	emit selectionChanged(selTrack_, selClip_);
	commitEdit();
}

void TimelineView::setSelectionSpeed(double speed)
{
	const TlClip *primary = selectedClipPtr();
	if (!primary || !std::isfinite(speed) || speed <= 0) return;
	const auto members = selectedPairs();
	bool grouped = false;
	for (const auto &p : members)
		grouped |= model_.tracks[p.first].clips[p.second].group != 0;
	if (individualSelection_ || !grouped) {
		applyToSelection([speed](TlClip &c) { c.speed = std::clamp(speed, 0.1, 20.0); });
		return;
	}
	double lo = 0, hi = std::numeric_limits<double>::max();
	qint64 anchor = std::numeric_limits<qint64>::max();
	for (const auto &p : members) {
		const TlTrack &t = model_.tracks[p.first];
		if (t.locked) return;
		const TlClip &c = t.clips[p.second];
		if (!std::isfinite(c.speed) || c.speed <= 0) return;
		lo = std::max(lo, 0.1 / c.speed);
		hi = std::min(hi, 20.0 / c.speed);
		anchor = std::min(anchor, c.outStartMs);
	}
	if (lo > hi) return;
	const double factor = std::clamp(speed / primary->speed, lo, hi);
	if (qFuzzyCompare(factor, 1.0)) return;
	for (const auto &p : members) {
		TlClip &c = model_.tracks[p.first].clips[p.second];
		c.speed *= factor;
		c.outStartMs = anchor + qint64(std::llround((c.outStartMs - anchor) / factor));
		c.clampFades();
	}
	syncTransitionDefaults(true);
	clampView();
	update();
	emit clipsChanged(); // Inspector coalesces continuous edits into one undo step
}

QRect TimelineView::favoriteRect(int track, int clip) const
{
	if (track < 0 || track >= model_.tracks.size() || clip < 0 ||
	    clip >= model_.tracks[track].clips.size()) return {};
	const TlClip &c = model_.tracks[track].clips[clip];
	if (model_.tracks[track].kind != TlTrack::Kind::Video ||
	    (c.type != TlClip::Type::Video && c.type != TlClip::Type::Image)) return {};
	const QRect r = clipPaintRect(track, clip);
	return r.width() >= 40 && r.height() >= 26 ? QRect(r.left() + 10, r.top() + 5, 18, 18) : QRect();
}

void TimelineView::toggleFavorite(int track, int clip)
{
	toggleSparkMark(track, clip, SparkMark::Favorite);
}

void TimelineView::toggleSparkMark(int track, int clip, SparkMark mark)
{
	if (track < 0 || track >= model_.tracks.size() || model_.tracks[track].locked ||
	    clip < 0 || clip >= model_.tracks[track].clips.size()) return;
	TlClip &c = model_.tracks[track].clips[clip];
	if (model_.tracks[track].kind != TlTrack::Kind::Video ||
	    (c.type != TlClip::Type::Video && c.type != TlClip::Type::Image)) return;
	bool &flag = mark == SparkMark::Must ? c.sparkMust : mark == SparkMark::Opener ? c.sparkOpener : c.favorite;
	flag = !flag;
	update();
	commitEdit();
}

void TimelineView::clickSparkStar(int track, int clip)
{
	if (track < 0 || track >= model_.tracks.size() || clip < 0 || clip >= model_.tracks[track].clips.size())
		return;
	const TlClip &c = model_.tracks[track].clips[clip];
	if (!c.sparkMust && !c.sparkOpener) {
		toggleSparkMark(track, clip, SparkMark::Favorite);
		return;
	}
	if (model_.tracks[track].locked)
		return;
	TlClip &lit = model_.tracks[track].clips[clip];
	lit.favorite = lit.sparkMust = lit.sparkOpener = false;
	update();
	commitEdit();
}

void TimelineView::applyToSelection(const std::function<void(TlClip &)> &fn)
{
	editClips(selectedPairs(false), fn);
}

QVector<QPair<int, int>> TimelineView::selectedVideoClips() const
{
	QVector<QPair<int, int>> videos;
	for (const auto &p : selectedPairs(false)) {
		const TlTrack &track = model_.tracks[p.first];
		const TlClip &c = track.clips[p.second];
		// Detached audio uses Type::Video too, but has no video to trim here.
		if (!track.locked && track.kind == TlTrack::Kind::Video && c.type == TlClip::Type::Video &&
		    c.srcLenMs() > 0)
			videos.append(p);
	}
	return videos;
}

qint64 TimelineView::selectedVideoDurationLimitMs() const
{
	qint64 limit = 0;
	for (const auto &p : selectedVideoClips()) {
		const qint64 duration = model_.tracks[p.first].clips[p.second].outDurationMs();
		limit = limit == 0 ? duration : std::min(limit, duration);
	}
	return limit;
}

int TimelineView::trimSelectedVideosToDuration(qint64 durationMs)
{
	if (durationMs < kMinClipMs || durationMs > selectedVideoDurationLimitMs())
		return 0;
	int changed = 0;
	for (const auto &p : selectedVideoClips()) {
		TlClip &c = model_.tracks[p.first].clips[p.second];
		// The dialog speaks in timeline time. Convert through each clip's own
		// speed, retaining its source in-point and never extending its footage.
		const qint64 end = std::min(c.srcEndMs, c.srcAtOutput(c.outStartMs + durationMs));
		if (end == c.srcEndMs)
			continue;
		c.srcEndMs = end;
		c.clampFades();
		++changed;
	}
	if (changed) {
		update();
		commitEdit();
	}
	return changed;
}

QVector<QPair<int, int>> TimelineView::imageTimeTargets(int track, int clip) const
{
	const auto still = [this](const QPair<int, int> &p) {
		const TlTrack &t = model_.tracks[p.first];
		const TlClip &c = t.clips[p.second];
		return !t.locked && t.kind == TlTrack::Kind::Video &&
		       (c.type == TlClip::Type::Image || c.type == TlClip::Type::Text);
	};
	QVector<QPair<int, int>> out;
	if (track < 0 || track >= model_.tracks.size() || clip < 0 || clip >= model_.tracks[track].clips.size() ||
	    !still({track, clip}))
		return out;
	// Right-clicking a clip outside the selection means THAT clip, as the
	// rest of this menu reads it.
	if (!isSelected(track, clip))
		return {{track, clip}};
	for (const auto &p : selectedPairs(false))
		if (still(p))
			out.append(p);
	return out;
}

int TimelineView::setImageTime(const QVector<QPair<int, int>> &clips, qint64 durationMs)
{
	if (durationMs < kMinImageTimeMs || durationMs > kMaxImageTimeMs || clips.isEmpty())
		return 0;
	// How much each target grows (or shrinks), per lane. Worked out on the
	// untouched model so every shift below is measured against where the clips
	// were, not against a lane half-way through changing.
	QHash<int, QVector<QPair<int, qint64>>> growth; // track -> (clip, change)
	int changed = 0;
	for (const auto &p : clips) {
		if (p.first < 0 || p.first >= model_.tracks.size() || p.second < 0 ||
		    p.second >= model_.tracks[p.first].clips.size() || model_.tracks[p.first].locked)
			continue;
		const TlClip &c = model_.tracks[p.first].clips[p.second];
		if (c.type != TlClip::Type::Image && c.type != TlClip::Type::Text)
			continue;
		const qint64 delta = durationMs - c.outDurationMs();
		if (delta == 0)
			continue;
		growth[p.first].append({p.second, delta});
		++changed;
	}
	if (!changed)
		return 0;

	// Every clip that starts at or after a changed clip's old end moves by that
	// clip's change: a run of pictures stays back to back, a gap after one
	// stays the gap it was. A clip overlapping the changed one (a transition)
	// is left where it is.
	QHash<QPair<int, int>, qint64> shift;
	for (auto it = growth.cbegin(); it != growth.cend(); ++it) {
		const TlTrack &t = model_.tracks[it.key()];
		for (int i = 0; i < t.clips.size(); ++i) {
			qint64 by = 0;
			for (const auto &g : it.value()) {
				const TlClip &target = t.clips[g.first];
				if (g.first != i && t.clips[i].outStartMs >= target.outEndMs())
					by += g.second;
			}
			if (by != 0)
				shift.insert({it.key(), i}, by);
		}
	}
	// Linked captions and grouped clips on other lanes go with what they
	// belong to. A lane being retimed itself already has its own answer.
	QHash<QPair<int, int>, qint64> partners;
	for (auto it = shift.cbegin(); it != shift.cend(); ++it)
		for (const auto &q : model_.relatedClips({it.key()}))
			if (!growth.contains(q.first) && !model_.tracks[q.first].locked && !partners.contains(q))
				partners.insert(q, it.value());

	for (auto it = growth.cbegin(); it != growth.cend(); ++it)
		for (const auto &g : it.value()) {
			TlClip &c = model_.tracks[it.key()].clips[g.first];
			// Through the clip's own speed, so it lasts exactly what was asked.
			const double sp = c.speed > 0.01 ? c.speed : 1.0;
			c.srcEndMs = c.srcStartMs + std::max<qint64>(1, qint64(std::llround(double(durationMs) * sp)));
			c.clampFades();
		}
	for (auto it = shift.cbegin(); it != shift.cend(); ++it)
		model_.tracks[it.key().first].clips[it.key().second].outStartMs += it.value();
	for (auto it = partners.cbegin(); it != partners.cend(); ++it)
		model_.tracks[it.key().first].clips[it.key().second].outStartMs += it.value();
	clampView();
	updateGeometry();
	update();
	commitEdit();
	return changed;
}

QVector<QPair<int, int>> TimelineView::selectedPairs(bool includeGroups) const
{
	// A selection can outlive the clips it names -- undo swaps the whole model
	// underneath it, and a shorter track leaves indices pointing past the end.
	// Dropping those here rather than trusting them keeps every caller (and the
	// comparator below, which dereferences them) safe.
	const auto live = [this](const QPair<int, int> &p) {
		return p.first >= 0 && p.first < model_.tracks.size() && p.second >= 0 &&
		       p.second < model_.tracks[p.first].clips.size();
	};
	QVector<QPair<int, int>> out;
	if (selTrack_ >= 0 && selClip_ >= 0 && live({selTrack_, selClip_}))
		out.append({selTrack_, selClip_});
	for (const auto &p : extraSel_)
		if (p != qMakePair(selTrack_, selClip_) && live(p))
			out.append(p);
	if (includeGroups && !individualSelection_ && !selTransition_)
		out = model_.relatedClips(out);
	// Sorted by track then time so callers can rely on a stable order.
	std::sort(out.begin(), out.end(), [this](const auto &a, const auto &b) {
		if (a.first != b.first)
			return a.first < b.first;
		return model_.tracks[a.first].clips[a.second].outStartMs <
		       model_.tracks[b.first].clips[b.second].outStartMs;
	});
	return out;
}

TlSpan TimelineView::selectionSpan() const
{
	TlSpan span;
	for (const auto &p : selectedPairs()) {
		const TlClip &c = model_.tracks[p.first].clips[p.second];
		span.fromMs = span.fromMs < 0 ? c.outStartMs : std::min(span.fromMs, c.outStartMs);
		span.toMs = std::max(span.toMs, c.outEndMs());
	}
	return span;
}

bool TimelineView::isSelected(int track, int clip) const
{
	return selectedPairs().contains({track, clip});
}

void TimelineView::selectClip(int track, int clip)
{
	individualSelection_ = false;
	selHeaderTrack_ = -1;
	selectedMarkerMs_ = -1;
	selectedEndMarker_ = false;
	selTransition_ = false;
	extraSel_.clear();
	if (track < 0 || track >= model_.tracks.size() || clip < 0 ||
	    clip >= model_.tracks[track].clips.size()) {
		selTrack_ = selClip_ = -1;
	} else {
		selTrack_ = track;
		selClip_ = clip;
	}
	emit selectionChanged(selTrack_, selClip_);
	update();
}

void TimelineView::addToSelection(int track, int clip)
{
	individualSelection_ = false;
	selHeaderTrack_ = -1;
	selectedMarkerMs_ = -1;
	selectedEndMarker_ = false;
	if (track < 0 || track >= model_.tracks.size() || clip < 0 ||
	    clip >= model_.tracks[track].clips.size())
		return;
	if (selTrack_ < 0) { // nothing yet: this becomes the primary
		selectClip(track, clip);
		return;
	}
	if (track == selTrack_ && clip == selClip_)
		return;
	extraSel_.insert({track, clip});
	update();
	// The primary is unchanged, so the arguments repeat -- but the SELECTION
	// grew, and the Inspector shows what the whole selection has in common.
	// Without this, Ctrl-clicking a second clip leaves the panel describing
	// only the first.
	emit selectionChanged(selTrack_, selClip_);
}

void TimelineView::selectAllClips()
{
	individualSelection_ = false;
	selHeaderTrack_ = -1;
	selectedMarkerMs_ = -1;
	selectedEndMarker_ = false;
	extraSel_.clear();
	for (int t = 0; t < model_.tracks.size(); ++t)
		for (int c = 0; c < model_.tracks[t].clips.size(); ++c) {
			if (selTrack_ < 0) { // nothing was selected: make the first primary
				selTrack_ = t;
				selClip_ = c;
				continue;
			}
			extraSel_.insert({t, c});
		}
	emit selectionChanged(selTrack_, selClip_);
	update();
}

QVector<TimelineView::ClipboardEntry> TimelineView::copySelection() const
{
	QVector<ClipboardEntry> out;
	for (const auto &p : selectedPairs()) {
		TlClip copy = model_.tracks[p.first].clips[p.second];
		if (individualSelection_)
			copy.group = 0;
		out.append({copy, p.first});
	}
	return out;
}

void TimelineView::pasteAt(const QVector<ClipboardEntry> &entries, qint64 atMs)
{
	auto independent = entries;
	for (auto &entry : independent) {
		entry.clip.objectId = TlClip::nextObjectId();
		entry.clip.randomClipFamily.clear();
	}
	pastePrepared(independent, atMs);
}

bool TimelineView::pasteInstancesAt(QVector<ClipboardEntry> &entries, qint64 atMs, QString *why)
{
	if (why) {
		why->clear();
	}
	const auto no = [why](const QString &reason) {
		if (why) {
			*why = reason;
		}
		return false;
	};
	if (std::none_of(model_.tracks.cbegin(), model_.tracks.cend(), [](const TlTrack &t) { return !t.locked; })) {
		return no(QStringLiteral("Unlock a track before pasting an instance."));
	}
	auto prepared = entries;
	QHash<quint64, QString> families;
	bool any = false;
	for (int i = 0; i < prepared.size(); ++i) {
		TlClip &copy = prepared[i].clip;
		copy.objectId = TlClip::nextObjectId();
		copy.randomClipFamily.clear();
		if (copy.type != TlClip::Type::Video || !copy.isRandomClip()) {
			continue;
		}
		const auto &original = entries[i].clip;
		const TlClip *source = nullptr;
		for (const TlTrack &track : std::as_const(model_.tracks)) {
			for (const TlClip &clip : track.clips) {
				if (clip.type == TlClip::Type::Video && clip.isRandomClip() &&
				    (clip.objectId == original.objectId ||
				     (!original.randomClipFamily.isEmpty() &&
				      clip.randomClipFamily == original.randomClipFamily))) {
					if (!source || clip.objectId == original.objectId) {
						source = &clip;
					}
				}
			}
		}
		if (!source) {
			return no(QStringLiteral(
				"The copied Random Clip is no longer in this project. Copy a live Random Clip first."));
		}
		const auto pool = random_clip_instances::options(*source);
		qint64 longest = std::max(copy.srcLenMs(), source->srcLenMs());
		if (!source->randomClipFamily.isEmpty()) {
			for (const TlTrack &track : std::as_const(model_.tracks)) {
				for (const TlClip &clip : track.clips) {
					if (clip.randomClipFamily == source->randomClipFamily) {
						longest = std::max(longest, clip.srcLenMs());
					}
				}
			}
		}
		const QString error =
			random_clip_instances::fitError(pool, longest, [this](int id) { return sourceDurationMs(id); });
		if (!error.isEmpty()) {
			return no(error);
		}
		QString family = source->randomClipFamily;
		if (family.isEmpty()) {
			family = families.value(source->objectId);
			if (family.isEmpty()) {
				family = QUuid::createUuid().toString(QUuid::WithoutBraces);
			}
			families.insert(source->objectId, family);
		}
		copy.randomClipFamily = family;
		random_clip_instances::applyOptions(copy, pool, copy.clipShown);
		any = true;
	}
	if (!any) {
		return no(QStringLiteral("Copy a Random Clip, then choose Paste as instance."));
	}
	// All validation is complete. Tag originals and insert copies as one edit.
	for (TlTrack &track : model_.tracks) {
		for (TlClip &clip : track.clips) {
			if (families.contains(clip.objectId)) {
				clip.randomClipFamily = families.value(clip.objectId);
			}
		}
	}
	for (int i = 0; i < entries.size(); ++i) {
		entries[i].clip.randomClipFamily = prepared[i].clip.randomClipFamily;
	}
	pastePrepared(prepared, atMs);
	return true;
}

bool TimelineView::makeRandomClipIndependent(int track, int clip)
{
	if (track < 0 || track >= model_.tracks.size() || model_.tracks[track].locked || clip < 0 ||
	    clip >= model_.tracks[track].clips.size() || model_.tracks[track].clips[clip].randomClipFamily.isEmpty()) {
		return false;
	}
	model_.tracks[track].clips[clip].randomClipFamily.clear();
	update();
	commitEdit();
	return true;
}

void TimelineView::pastePrepared(const QVector<ClipboardEntry> &entries, qint64 atMs)
{
	individualSelection_ = false;
	if (entries.isEmpty())
		return;
	qint64 earliest = std::numeric_limits<qint64>::max();
	for (const ClipboardEntry &e : entries)
		earliest = std::min(earliest, e.clip.outStartMs);

	extraSel_.clear();
	selTrack_ = selClip_ = -1;
	// Pasted linked clips are linked to each other, not to the clips they were
	// copied from: each group copied gets a new id.
	QHash<int, int> relink, regroup;
	for (const ClipboardEntry &e : entries) {
		// Back onto its own track when that still exists and accepts it,
		// otherwise the nearest track of the right kind.
		int track = e.track;
		if (track < 0 || track >= model_.tracks.size() || model_.tracks[track].locked)
			track = -1;
		if (track < 0)
			for (int i = 0; i < model_.tracks.size(); ++i)
				if (!model_.tracks[i].locked) {
					track = i;
					break;
				}
		if (track < 0)
			continue; // every track is locked
		TlClip c = e.clip;
		c.outStartMs = std::max<qint64>(0, atMs + (e.clip.outStartMs - earliest));
		if (c.link != 0) {
			if (!relink.contains(c.link))
				relink.insert(c.link, model_.nextLinkId());
			c.link = relink.value(c.link);
		}
		if (c.group != 0) {
			if (!regroup.contains(c.group))
				regroup.insert(c.group, model_.nextGroupId());
			c.group = regroup.value(c.group);
		}
		model_.tracks[track].clips.append(c);
		const int idx = int(model_.tracks[track].clips.size()) - 1;
		if (selTrack_ < 0) {
			selTrack_ = track;
			selClip_ = idx;
		} else {
			extraSel_.insert({track, idx});
		}
	}
	emit selectionChanged(selTrack_, selClip_);
	clampView();
	updateGeometry();
	update();
	commitEdit();
}

void TimelineView::nudgeSelection(qint64 deltaMs)
{
	const auto sel = selectedPairs();
	if (sel.isEmpty() || deltaMs == 0)
		return;
	// All or nothing: shifting only the unlocked half of a selection would
	// silently break the arrangement the user set up.
	for (const auto &p : sel)
		if (model_.tracks[p.first].locked)
			return;
	// Moving left is limited by whichever selected clip is nearest zero, so the
	// group keeps its shape instead of collapsing against the start.
	if (deltaMs < 0) {
		qint64 room = std::numeric_limits<qint64>::max();
		for (const auto &p : sel)
			room = std::min(room, model_.tracks[p.first].clips[p.second].outStartMs);
		deltaMs = -std::min(room, -deltaMs);
		if (deltaMs == 0)
			return;
	}
	for (const auto &p : sel)
		model_.tracks[p.first].clips[p.second].outStartMs += deltaMs;
	syncTransitionDefaults(true);
	clampView();
	updateGeometry();
	update();
	emit clipsChanged();
}

void TimelineView::addMarker(qint64 atMs, const QString &label)
{
	if (atMs < 0)
		return;
	if (model_.markers.contains(atMs)) {
		if (!label.trimmed().isEmpty())
			renameMarker(atMs, label);
		return;
	}
	QString name = label.trimmed().left(120);
	if (name.isEmpty()) {
		int number = 1;
		do {
			name = QStringLiteral("Marker %1").arg(number++);
		} while (model_.markerLabels.values().contains(name));
	}
	model_.markers.append(atMs);
	std::sort(model_.markers.begin(), model_.markers.end());
	model_.markerLabels.insert(atMs, name);
	selectedMarkerMs_ = atMs;
	selectedEndMarker_ = false;
	spanCache_ = -1;
	clampView();
	update();
	notifyView();
	commitEdit();
}

bool TimelineView::renameMarker(qint64 atMs, const QString &label)
{
	if (!model_.markers.contains(atMs))
		return false;
	const QString name = label.trimmed().left(120);
	if (model_.markerLabels.value(atMs) == name)
		return false;
	if (name.isEmpty())
		model_.markerLabels.remove(atMs);
	else
		model_.markerLabels.insert(atMs, name);
	selectedMarkerMs_ = atMs;
	selectedEndMarker_ = false;
	update();
	commitEdit();
	return true;
}

bool TimelineView::removeMarker(qint64 atMs)
{
	if (!model_.markers.removeOne(atMs))
		return false;
	model_.markerLabels.remove(atMs);
	if (selectedMarkerMs_ == atMs)
		selectedMarkerMs_ = -1;
	spanCache_ = -1;
	clampView();
	update();
	notifyView();
	commitEdit();
	return true;
}

void TimelineView::setVideoEnd(qint64 endMs)
{
	endMs = std::max<qint64>(1, endMs);
	if (model_.videoEndMs == endMs)
		return;
	model_.videoEndMs = endMs;
	selectedEndMarker_ = true;
	selectedMarkerMs_ = -1;
	spanCache_ = -1;
	clampView();
	update();
	notifyView();
	commitEdit();
}

void TimelineView::resetVideoEnd()
{
	if (model_.videoEndMs < 0)
		return;
	model_.videoEndMs = -1;
	selectedEndMarker_ = false;
	spanCache_ = -1;
	clampView();
	update();
	notifyView();
	commitEdit();
}

void TimelineView::editMarkerName(qint64 atMs)
{
	if (!model_.markers.contains(atMs))
		return;
	bool accepted = false;
	const QString name = QInputDialog::getText(this, QStringLiteral("Rename marker"), QStringLiteral("Marker name"),
		QLineEdit::Normal, markerLabel(atMs), &accepted);
	if (accepted)
		renameMarker(atMs, name);
}

void TimelineView::showMarkerMenu(const QPoint &pos, const QPoint &globalPos)
{
	const MarkerHit hit = markerAt(pos);
	const qint64 atMs = hit.valid() ? hit.timeMs : pos.x() < contentRect().x()
		? std::max<qint64>(0, playheadMs_) : xToMs(pos.x());
	if (hit.valid()) {
		selectedMarkerMs_ = hit.end ? -1 : hit.timeMs;
		selectedEndMarker_ = hit.end;
	}
	QMenu menu(this);
	QAction *add = menu.addAction(QStringLiteral("Add marker here"));
	add->setEnabled(!model_.markers.contains(atMs));
	connect(add, &QAction::triggered, this, [this, atMs]() { addMarker(atMs); });
	if (hit.valid() && !hit.end) {
		connect(menu.addAction(QStringLiteral("Rename marker…")), &QAction::triggered, this,
			[this, atMs]() { editMarkerName(atMs); });
		connect(menu.addAction(QStringLiteral("Delete marker")), &QAction::triggered, this,
			[this, atMs]() { removeMarker(atMs); });
	}
	menu.addSeparator();
	connect(menu.addAction(QStringLiteral("Set video end here")), &QAction::triggered, this,
		[this, atMs]() { setVideoEnd(atMs); });
	QAction *reset = menu.addAction(QStringLiteral("Use clips’ end (automatic)"));
	reset->setEnabled(model_.hasVideoEnd());
	connect(reset, &QAction::triggered, this, &TimelineView::resetVideoEnd);
	update();
	menu.exec(globalPos);
}

void TimelineView::cancelMarkerDrag()
{
	if (mode_ != Mode::MarkerDrag)
		return;
	mode_ = Mode::None;
	markerDragFromMs_ = markerDragTimeMs_ = -1;
	markerDragEnd_ = false;
	dragMoved_ = false;
	dragSpanMs_ = -1;
	snapLineMs_ = -1;
	spanCache_ = -1;
	unsetCursor();
	clampView();
	update();
}

void TimelineView::toggleMarkerAtPlayhead()
{
	if (playheadMs_ < 0)
		return;
	// Within a few pixels counts as the same marker, so the key removes the one
	// you can see rather than stacking a second on top of it.
	const qint64 tol = std::max<qint64>(1, xToMs(contentRect().x() + 6) - xToMs(contentRect().x()));
	for (int i = 0; i < model_.markers.size(); ++i)
		if (std::llabs(model_.markers[i] - playheadMs_) <= tol) {
			removeMarker(model_.markers[i]);
			return;
		}
	addMarker(playheadMs_);
}

qint64 TimelineView::markerNear(qint64 fromMs, bool forward) const
{
	qint64 best = -1;
	for (const qint64 m : model_.markers) {
		if (forward ? (m > fromMs + 1) : (m < fromMs - 1))
			if (best < 0 || std::llabs(m - fromMs) < std::llabs(best - fromMs))
				best = m;
	}
	if (model_.hasVideoEnd()) {
		const qint64 end = model_.videoEndMs;
		if ((forward ? end > fromMs + 1 : end < fromMs - 1) &&
		    (best < 0 || std::llabs(end - fromMs) < std::llabs(best - fromMs)))
			best = end;
	}
	return best;
}

void TimelineView::splitAtPlayhead()
{
	if (playheadMs_ < 0)
		return;
	// With clips selected, only those are split: selecting one clip on a busy
	// timeline and pressing S used to cut every lane under the playhead. With
	// nothing selected, everything under the playhead is split, as before.
	QSet<QPair<int, int>> only;
	if (!selTransition_)
		for (const auto &p : selectedPairs(false))
			only.insert(p);
	bool any = false;
	for (int ti = 0; ti < model_.tracks.size(); ++ti) {
		TlTrack &t = model_.tracks[ti];
		if (t.locked)
			continue;
		// Iterate over the original count: the halves appended below must not be
		// re-split by this same pass.
		const int n = int(t.clips.size());
		for (int ci = 0; ci < n; ++ci) {
			if (!only.isEmpty() && !only.contains({ti, ci}))
				continue;
			TlClip &c = t.clips[ci];
			if (!c.coversOutput(playheadMs_))
				continue;
			const qint64 cut = playheadMs_ - c.outStartMs;
			if (cut < kMinClipMs || c.outDurationMs() - cut < kMinClipMs)
				continue; // too close to an edge to leave usable halves
			TlClip right = c;
			right.objectId = TlClip::nextObjectId();
			right.randomClipFamily.clear();
			const qint64 srcCut = c.srcAtOutput(playheadMs_);
			if (right.isRandomClip()) // the second half of every choice
				clip_variations::shiftOthers(right, srcCut - c.srcStartMs);
			c.srcEndMs = srcCut;
			right.srcStartMs = srcCut;
			right.outStartMs = playheadMs_;
			if (c.freeDuration()) { // stills/captions have no source clock
				c.srcEndMs = c.srcStartMs + cut;
				right.srcStartMs = 0;
				right.srcEndMs = right.srcEndMs - c.srcEndMs;
			}
			splitFades(c, right);
			t.clips.append(right);
			any = true;
		}
	}
	if (!any)
		return;
	extraSel_.clear();
	update();
	commitEdit();
}

void TimelineView::deleteSelected()
{
	cancelMarkerDrag();
	if (selectedEndMarker_) {
		resetVideoEnd();
		return;
	}
	if (selectedMarkerMs_ >= 0) {
		removeMarker(selectedMarkerMs_);
		return;
	}
	if (hasSelection())
		selHeaderTrack_ = -1;
	if (selHeaderTrack_ >= 0 && selHeaderTrack_ < model_.tracks.size()) {
		deleteTrack(selHeaderTrack_);
		return;
	}
	// Delete on a selected transition removes the TRANSITION -- the clips stay
	// and snap together. Deleting the clip under it would be a nasty surprise.
	if (selTransition_) {
		removeSelectedTransition();
		return;
	}
	const auto sel = selectedPairs(false);
	if (sel.isEmpty())
		return;
	// Remove from the highest index down so earlier indices stay valid.
	QVector<QPair<int, int>> ordered = sel;
	std::sort(ordered.begin(), ordered.end(), [](const auto &a, const auto &b) {
		if (a.first != b.first)
			return a.first > b.first;
		return a.second > b.second;
	});
	bool removed = false;
	for (const auto &p : ordered) {
		TlTrack &t = model_.tracks[p.first];
		if (t.locked || p.second < 0 || p.second >= t.clips.size())
			continue;
		// Auto ripple: close the gap by pulling every later clip on this track left.
		const qint64 gapStart = t.clips[p.second].outStartMs;
		const qint64 gapLen = t.clips[p.second].outDurationMs();
		t.clips.remove(p.second);
		if (t.ripple)
			for (TlClip &c : t.clips)
				if (c.outStartMs >= gapStart)
					c.outStartMs = std::max<qint64>(0, c.outStartMs - gapLen);
		removed = true;
	}
	if (!removed)
		return;
	extraSel_.clear();
	selClip_ = -1;
	emit selectionChanged(selTrack_, -1);
	clampView();
	updateGeometry();
	update();
	commitEdit();
}

void TimelineView::splitClip(int track, int clip, qint64 atOutMs)
{
	if (track < 0 || track >= model_.tracks.size())
		return;
	TlTrack &t = model_.tracks[track];
	if (t.locked || clip < 0 || clip >= t.clips.size())
		return;
	TlClip &a = t.clips[clip];
	if (atOutMs <= a.outStartMs + kMinClipMs || atOutMs >= a.outEndMs() - kMinClipMs)
		return;
	const qint64 splitSrc = a.srcAtOutput(atOutMs);
	TlClip b = a;
	b.objectId = TlClip::nextObjectId();
	b.randomClipFamily.clear();
	b.srcStartMs = splitSrc;
	if (b.isRandomClip()) // the second half of every choice
		clip_variations::shiftOthers(b, splitSrc - a.srcStartMs);
	b.outStartMs = atOutMs;
	a.srcEndMs = splitSrc;
	splitFades(a, b);
	t.clips.insert(clip + 1, b);
	selClip_ = clip + 1;
	update();
	emit selectionChanged(track, selClip_);
	commitEdit();
}

bool TimelineView::canAutoSplit(int track, int clip) const
{
	if (track < 0 || track >= model_.tracks.size())
		return false;
	const TlTrack &lane = model_.tracks[track];
	if (lane.locked || lane.kind != TlTrack::Kind::Video || clip < 0 || clip >= lane.clips.size())
		return false;
	const TlClip &video = lane.clips[clip];
	return video.type == TlClip::Type::Video && video.sourceId > 0 &&
	       !missingSources_.contains(video.sourceId) && video.srcStartMs >= 0 &&
	       video.srcEndMs > video.srcStartMs && video.outDurationMs() >= 2 * kMinClipMs;
}

bool TimelineView::applyAutoSplit(int track, int clip, const QVector<SceneSplitPart> &parts)
{
	if (!canAutoSplit(track, clip) || parts.size() < 2)
		return false;
	TlTrack &lane = model_.tracks[track];
	const TlClip original = lane.clips[clip];
	const qint64 originalDuration = original.outDurationMs();
	const qint64 originalEnd = original.outStartMs + originalDuration;
	QVector<TlClip> split;
	split.reserve(parts.size());
	qint64 sourceStart = original.srcStartMs;
	qint64 timelineStart = original.outStartMs;
	for (const SceneSplitPart &part : parts) {
		if (part.source.fromMs != sourceStart || !part.source.isValid() ||
		    part.source.toMs > original.srcEndMs || part.timeline.fromMs != timelineStart ||
		    part.timeline.durationMs() < kMinClipMs || part.timeline.toMs > originalEnd)
			return false;
		TlClip piece = original;
		piece.srcStartMs = part.source.fromMs;
		piece.srcEndMs = part.source.toMs;
		piece.outStartMs = part.timeline.fromMs;
		const qint64 duration = part.timeline.durationMs();
		// Individual rounding can make adjacent retimed parts overlap or gap.
		// Match the reviewed boundaries when the original rate rounds differently.
		if (piece.outDurationMs() != duration)
			piece.speed = piece.srcLenMs() / double(duration);
		if (piece.outDurationMs() != duration)
			return false;
		const qint64 head = piece.outStartMs - original.outStartMs;
		if (head > 0) {
			piece.objectId = TlClip::nextObjectId();
			piece.randomClipFamily.clear();
			piece.transition = {};
			piece.fadeInMs = 0;
			rebaseClipKeyframes(piece, head);
			for (ClipWordTime &word : piece.words) {
				word.startMs -= head;
				word.endMs -= head;
			}
		}
		const bool last = part.timeline.toMs == originalEnd;
		if (!last)
			piece.fadeOutMs = 0;
		piece.clampFades();
		for (ComponentInstance &component : piece.components) {
			preserveKeyPressZoomTiming(component, head, originalDuration);
			if (head > 0)
				component.inMs = 0;
			if (!last)
				component.outMs = 0;
		}
		clip_variations::shiftOthers(piece, piece.srcStartMs - original.srcStartMs);
		clip_variations::syncShown(piece);
		split.append(std::move(piece));
		sourceStart = part.source.toMs;
		timelineStart = part.timeline.toMs;
	}
	if (sourceStart != original.srcEndMs || timelineStart != originalEnd)
		return false;
	lane.clips.insert(clip + 1, split.size() - 1, TlClip{});
	std::move(split.begin(), split.end(), lane.clips.begin() + clip);
	selectClip(track, clip);
	commitEdit();
	return true;
}

// Put a new effect clip on `track` starting at `atOutMs`. Used by the effect
// track's context menu, so the clip lands on the track you right-clicked and at
// the point you clicked -- not on whichever track a generic "add" would pick.
void TimelineView::addEffectClipAt(int track, qint64 atOutMs, FxType type)
{
	if (track < 0 || track >= model_.tracks.size())
		return;
	TlTrack &t = model_.tracks[track];
	if (t.locked || t.kind != TlTrack::Kind::Effect)
		return;
	TlClip c;
	c.type = TlClip::Type::Effect;
	c.srcStartMs = 0;
	c.srcEndMs = 3000; // freely stretchable, like a caption
	c.outStartMs = std::max<qint64>(0, atOutMs);
	// The fx field is still filled in so the clip's LABEL and the older
	// readers keep working; what actually renders is the component.
	c.fx.enabled = false;
	if (type != FxType::Count) {
		c.fx.type = type;
		c.fx.params = fxDefaults(type);
		c.components.append(
			TlClip::newEffectComponent(effectComponentId(type), fxDefaults(type)));
	}
	t.clips.append(c);
	selTrack_ = track;
	selClip_ = t.clips.size() - 1;
	extraSel_.clear();
	selTransition_ = false;
	clampView();
	updateGeometry();
	update();
	emit selectionChanged(selTrack_, selClip_);
	commitEdit(); // repaints the preview and records one undo step
}

// The clip that starts next on this track, or -1. "Next" is by start time, not
// by index: clips are stored unordered.
int TimelineView::clipAfter(int track, int clip) const
{
	if (track < 0 || track >= model_.tracks.size())
		return -1;
	const TlTrack &t = model_.tracks[track];
	if (clip < 0 || clip >= t.clips.size())
		return -1;
	const qint64 from = t.clips[clip].outStartMs;
	int best = -1;
	for (int i = 0; i < t.clips.size(); ++i) {
		if (i == clip || t.clips[i].outStartMs <= from)
			continue;
		if (best < 0 || t.clips[i].outStartMs < t.clips[best].outStartMs)
			best = i;
	}
	return best;
}

// How much two clips on a track already overlap, in ms (0 when they do not).
qint64 TimelineView::overlapWith(int track, int a, int b) const
{
	if (track < 0 || track >= model_.tracks.size() || a < 0 || b < 0)
		return 0;
	const TlTrack &t = model_.tracks[track];
	if (a >= t.clips.size() || b >= t.clips.size())
		return 0;
	const qint64 lo = std::max(t.clips[a].outStartMs, t.clips[b].outStartMs);
	const qint64 hi = std::min(t.clips[a].outEndMs(), t.clips[b].outEndMs());
	return std::max<qint64>(0, hi - lo);
}

// Slide the following clip back so it overlaps this one, which IS the
// transition. Everything after it moves by the same amount, so the rest of the
// track keeps its spacing rather than the next clip landing on top of it.
void TimelineView::makeTransitionWithNext(int track, int clip)
{
	const int nx = clipAfter(track, clip);
	if (track < 0 || track >= model_.tracks.size() || nx < 0)
		return;
	TlTrack &t = model_.tracks[track];
	if (t.locked)
		return;
	// A second, or a third of the shorter clip if that is less -- an overlap
	// longer than either clip has nothing left to fade from.
	const qint64 shorter = std::min(t.clips[clip].outDurationMs(), t.clips[nx].outDurationMs());
	const int preferred = model_.defaults.transitionMs > 0 ? model_.defaults.transitionMs : 1000;
	const qint64 want = std::max<qint64>(kMinClipMs, std::min<qint64>(preferred, shorter / 3));
	// Close any gap first, then overlap by `want`.
	const qint64 shift = t.clips[nx].outStartMs - (t.clips[clip].outEndMs() - want);
	if (shift == 0)
		return;
	const qint64 from = t.clips[nx].outStartMs;
	for (TlClip &c : t.clips)
		if (c.outStartMs >= from)
			c.outStartMs = std::max<qint64>(0, c.outStartMs - shift);
	t.clips[nx].transition.enabled = true;
	selTrack_ = track;
	selClip_ = nx;
	selTransition_ = true; // select the transition, so its settings are right there
	extraSel_.clear();
	clampView();
	updateGeometry();
	update();
	emit selectionChanged(selTrack_, selClip_);
	commitEdit();
}

void TimelineView::showKeyMenu(const KeyHit &hit, const QPoint &globalPos)
{
	if (!hit.valid() || hit.track >= model_.tracks.size() ||
	    hit.clip >= model_.tracks[hit.track].clips.size())
		return;
	const bool locked = model_.tracks[hit.track].locked;
	const qint64 outMs = model_.tracks[hit.track].clips[hit.clip].outStartMs + hit.tMs;

	QMenu menu(this);
	QAction *goTo = menu.addAction(QStringLiteral("Go to this keyframe"));
	QAction *del = menu.addAction(QStringLiteral("Delete keyframe"));
	// One pip can stand for several channels keyed at the same instant, and
	// deleting "the keyframe" then takes all of them. Say so rather than
	// letting it be a surprise.
	del->setToolTip(QStringLiteral("Removes every channel keyed at this moment."));
	disableBecause(del, !locked,
		       QStringLiteral("This lane is locked. Right-click the lane header and choose "
				      "Unlock track to edit its keyframes."));
	explainDisabled(&menu);

	const QAction *chosen = menu.exec(globalPos);
	if (chosen == goTo) {
		playheadMs_ = outMs;
		emitScrubAt(playheadMs_);
		update();
	} else if (chosen == del && !locked) {
		if (removeClipKeysAt(model_.tracks[hit.track].clips[hit.clip], hit.tMs)) {
			update();
			commitEdit();
		}
	}
}

void TimelineView::showClipMenu(int track, int clip, const QPoint &globalPos, qint64 atOutMs)
{
	const bool locked = model_.tracks[track].locked;
	// The one reason most greyed entries share: the lane is locked.
	const QString lockedWhy = QStringLiteral(
		"This lane is locked, so its clips cannot change. Right-click the lane header "
		"(or the lock icon) and choose Unlock track.");
	QMenu menu(this);
	menu.setObjectName(QStringLiteral("timelineClipMenu"));
	auto *timing = new QMenu(QStringLiteral("Timing"), &menu);
	auto *organize = new QMenu(QStringLiteral("Organize"), &menu);
	auto *audio = new QMenu(QStringLiteral("Audio and captions"), &menu);
	auto *exports = new QMenu(QStringLiteral("Export"), &menu);
	const TlClip &menuClip = model_.tracks[track].clips[clip];
	const bool isFx = menuClip.type == TlClip::Type::Effect;
	auto *pasteInstance = menu.addAction(QStringLiteral("Paste as instance"));
	pasteInstance->setObjectName(QStringLiteral("pasteRandomClipInstanceAction"));
	disableBecause(pasteInstance, canPasteInstances_, QStringLiteral("Copy a Random Clip first."));
	pasteInstance->setToolTip(QStringLiteral(
		"Link footage choices, start times and XY offsets. Each copy keeps its own duration and effects."));
	QAction *independent = nullptr;
	if (!menuClip.randomClipFamily.isEmpty()) {
		independent = organize->addAction(QStringLiteral("Make Random Clip independent"));
		independent->setObjectName(QStringLiteral("makeRandomClipIndependentAction"));
		disableBecause(independent, !locked, lockedWhy);
	}

	QAction *inspect = menu.addAction(QStringLiteral("Show in inspector"));
	QAction *keys = menu.addAction(QStringLiteral("Keyframes…"));
	QAction *findMissing = nullptr;
	const int menuSource = menuClip.sourceId;
	if ((menuClip.type == TlClip::Type::Video || menuClip.type == TlClip::Type::Image) &&
	    missingSources_.contains(menuSource)) {
		findMissing = menu.addAction(QStringLiteral("Find missing file…"));
		findMissing->setObjectName(QStringLiteral("findMissingMediaAction"));
	}

	// Export just this stretch. Right-clicking a clip that is not part of the
	// current selection means THAT clip -- picking it up as a selection first
	// would be a click nobody asked for -- so the span is worked out here
	// rather than read off selectionSpan().
	const bool inSel = isSelected(track, clip);
	const auto sel = selectedPairs(false);
	TlSpan exportSpan;
	if (inSel && sel.size() > 1) {
		exportSpan = selectionSpan();
	} else {
		exportSpan.fromMs = menuClip.outStartMs;
		exportSpan.toMs = menuClip.outEndMs();
	}
	QAction *exportSel = exports->addAction(
		(inSel && sel.size() > 1)
			? QStringLiteral("Export selection…  (%1 clips)").arg(sel.size())
			: QStringLiteral("Export this clip…"));
	exportSel->setToolTip(QStringLiteral(
		"Opens the usual Export window for just this stretch of the timeline — every "
		"track inside it, so the excerpt looks like what you were watching."));
	const auto separate = separate_clips::targets(model_, selectedPairs());
	auto *exportSeparate = exports->addAction(QStringLiteral("Export clips separately…  (%1 clips)").arg(separate.size()));
	exportSeparate->setObjectName(QStringLiteral("exportClipsSeparatelyAction"));
	exportSeparate->setEnabled(!separate.isEmpty());
	exportSeparate->setToolTip(QStringLiteral(
		"One file per selected picture clip with its own trims, speed, effects and linked audio. "
		"Choose filenames and quality settings for the batch. The project end marker does not limit these files."));
	// Two or more clips selected, and this is one of them: offer to shuffle
	// just those. The window runs it with the Randomize panel's other options
	// (keep, strength, avoid-same) and "only the selected clips" forced on, so
	// the menu is the fast route to the panel's most common setting.
	QAction *randomSel = nullptr;
	if (inSel && sel.size() > 1) {
		randomSel = organize->addAction(
			QStringLiteral("Randomize order of selected clips  (%1)").arg(sel.size()));
		randomSel->setToolTip(QStringLiteral(
			"Shuffle these clips among their own slots. Everything else stays put; "
			"Ctrl+Z brings the previous order back."));
		disableBecause(randomSel, !locked, lockedWhy);
	}
	QAction *setDuration = nullptr;
	const auto videos = selectedVideoClips();
	const qint64 durationLimit = selectedVideoDurationLimitMs();
	if (inSel && menuClip.type == TlClip::Type::Video &&
	    model_.tracks[track].kind == TlTrack::Kind::Video && videos.size() > 1) {
		setDuration = timing->addAction(QStringLiteral("Set duration…  (%1 video clips)").arg(videos.size()));
		setDuration->setToolTip(QStringLiteral(
			"Trim the selected videos to the same duration, up to the shortest selected clip. "
			"Their start times and playback speeds stay the same. Locked tracks are not changed."));
		disableBecause(setDuration, !locked && durationLimit >= kMinClipMs,
			       locked ? lockedWhy
				      : QStringLiteral("The shortest selected video is already shorter than 0.1 seconds."));
	}
	// An effect clip animates its own parameters, not a transform, so the
	// transform keyframe editor would be empty and misleading.
	disableBecause(keys, !locked && !isFx,
		       locked ? lockedWhy
			      : QStringLiteral("An effect clip has no position or scale to key. Its own "
					       "settings are animated from the Inspector."));
	QAction *fxToggle = isFx ? organize->addAction(menuClip.fx.enabled
							  ? QStringLiteral("Disable effect")
							  : QStringLiteral("Enable effect"))
				 : nullptr;
	QAction *fxRename = isFx ? organize->addAction(QStringLiteral("Rename effect…")) : nullptr;
	disableBecause(fxToggle, !locked, lockedWhy);
	disableBecause(fxRename, !locked, lockedWhy);
	// "Stay on for the whole video": start at 0, end where the last media
	// clip ends. Greyed when there is no media to measure against.
	QAction *fitAll = timing->addAction(QStringLiteral("Fit to whole timeline"));
	fitAll->setToolTip(QStringLiteral(
		"Start at 0 and end where the last video or audio clip ends, so this is on screen for "
		"the whole video. A media clip is re-timed (its speed changes) to fit."));
	disableBecause(fitAll, !locked && mediaEndMs(track, clip) > 0,
		       locked ? lockedWhy
			      : QStringLiteral("This is the only clip on the timeline, so there is nothing "
					       "to measure it against. Add a video, audio or other clip "
					       "first; this one then stretches from 0 to where the last "
					       "one ends."));
	QAction *split = menu.addAction(QStringLiteral("Split here"));
	const TlClip &c = model_.tracks[track].clips[clip];
	disableBecause(split,
		       !locked && atOutMs > c.outStartMs + kMinClipMs &&
			       atOutMs < c.outEndMs() - kMinClipMs,
		       locked ? lockedWhy
			      : QStringLiteral("The split lands where you right-clicked, and that is too "
					       "close to the clip's edge (each half needs at least %1 ms). "
					       "Right-click further inside the clip.")
					.arg(kMinClipMs));
	QAction *autoSplit = nullptr;
	if (model_.tracks[track].kind == TlTrack::Kind::Video && c.type == TlClip::Type::Video && c.sourceId > 0) {
		autoSplit = menu.addAction(QStringLiteral("Auto Split (FFmpeg)…"));
		autoSplit->setObjectName(QStringLiteral("timelineAutoSplitAction"));
		autoSplit->setToolTip(QStringLiteral("Detect scene changes in this clip and preview the parts before splitting."));
		disableBecause(autoSplit, canAutoSplit(track, clip),
			       locked ? lockedWhy
				      : missingSources_.contains(c.sourceId)
					? QStringLiteral("Find the missing video file before detecting scenes.")
					: QStringLiteral("The clip is too short to split into two usable parts."));
	}
	// Slip: another moment of the same footage, without trimming or moving.
	QAction *slip = timing->addAction(QStringLiteral("Slip…"));
	{
		QString why;
		const bool can = canSlip(track, clip, &why);
		slip->setToolTip(QStringLiteral("Keep this clip where it is and as long as it is, and pick a "
						"different moment of its footage, in a window of its own."));
		disableBecause(slip, can, why);
	}
	// Random clip: this slot, several clips -- one version of the video each
	// (Export > Variations), the way a Random text has several texts.
	QAction *randomAct = nullptr;
	if (menuClip.type == TlClip::Type::Video) {
		const bool directConversion = !menuClip.isRandomClip() &&
					      model_.tracks[track].kind == TlTrack::Kind::Video;
		randomAct =
			directConversion
				? menu.addAction(QStringLiteral("Convert to Random Clip"))
				: organize->addAction(menuClip.isRandomClip()
							      ? QStringLiteral("Make normal clip  (keep the one shown)")
							      : QStringLiteral("Make random clip"));
		randomAct->setObjectName(QStringLiteral("timelineConvertRandomClip"));
		randomAct->setToolTip(
			menuClip.isRandomClip()
				? QStringLiteral("Back to one clip: the one showing now stays, the others are dropped. "
						 "Ctrl+Z brings them back.")
				: QStringLiteral("Keep this clip as option 1 and add alternatives in the Inspector. "
						 "Variations can export each choice; Spark picks one per video. "
						 "Timing, effects and animation stay intact."));
		disableBecause(randomAct, !locked && menuClip.soundRule == 0 && menuClip.tts.isEmpty(),
			       locked			  ? lockedWhy
			       : menuClip.soundRule != 0 ? QStringLiteral("A sound rule places this sound. Choose "
									  "Convert to normal clips on the Sounds lane "
									  "first.")
							  : QStringLiteral("A narration's captions are timed to its "
									   "words, so it cannot swap in other "
									   "footage."));
	}
	QAction *favorite = nullptr, *mustInclude = nullptr, *opener = nullptr;
	if (model_.tracks[track].kind == TlTrack::Kind::Video &&
	    (menuClip.type == TlClip::Type::Video || menuClip.type == TlClip::Type::Image)) {
		favorite = organize->addAction(QStringLiteral("Favorite for Spark"));
		favorite->setObjectName(QStringLiteral("timelineFavoriteSpark"));
		favorite->setCheckable(true);
		favorite->setChecked(menuClip.favorite);
		disableBecause(favorite, !locked, lockedWhy);
		mustInclude = organize->addAction(QStringLiteral("Must include in Spark"));
		mustInclude->setObjectName(QStringLiteral("timelineSparkMust"));
		mustInclude->setToolTip(QStringLiteral("Every Spark video picks this clip as one of its favorites."));
		mustInclude->setCheckable(true);
		mustInclude->setChecked(menuClip.sparkMust);
		disableBecause(mustInclude, !locked, lockedWhy);
		opener = organize->addAction(QStringLiteral("Opening clip for Spark"));
		opener->setObjectName(QStringLiteral("timelineSparkOpener"));
		opener->setToolTip(QStringLiteral("Every Spark video starts with this clip; several opening clips take turns."));
		opener->setCheckable(true);
		opener->setChecked(menuClip.sparkOpener);
		disableBecause(opener, !locked, lockedWhy);
	}
	QAction *dup = menu.addAction(QStringLiteral("Duplicate"));
	disableBecause(dup, !locked, lockedWhy);
	// Linked clips (TlClip::link) move as one. A linked clip offers to let its
	// group go; a selection of several unlinked clips offers to become one.
	QAction *unlinkAct = nullptr, *linkAct = nullptr;
	if (menuClip.link != 0) {
		const int n = int(model_.linkedClips(menuClip.link).size());
		unlinkAct = organize->addAction(QStringLiteral("Unlink  (%1 linked clips)").arg(n));
		unlinkAct->setToolTip(QStringLiteral(
			"These clips stop moving together: each one can then be dragged on its own. "
			"Ctrl+Z links them again."));
		disableBecause(unlinkAct, !locked, lockedWhy);
	} else if (inSel && sel.size() > 1) {
		linkAct = organize->addAction(QStringLiteral("Link selected clips  (%1)").arg(sel.size()));
		linkAct->setToolTip(QStringLiteral(
			"From now on, clicking any of them selects all of them, so they move as one."));
		disableBecause(linkAct, !locked, lockedWhy);
	}
	// Transitions are made by OVERLAPPING two clips -- there is no transition
	// object to create. That is a good model (moving a clip retimes the
	// transition for free) but an invisible one: with no button anywhere, the
	// reasonable conclusion is that the editor has no transitions. This command
	// makes the overlap for you, and after using it once the model is obvious.
	QAction *mkTr = nullptr;
	const int nextClip = clipAfter(track, clip);
	if (TimelineModel::isPictureKind(model_.tracks[track].kind)) {
		const bool already = overlapWith(track, clip, nextClip) > 0;
		mkTr = timing->addAction(already ? QStringLiteral("Transition already here")
					      : QStringLiteral("Make transition with next clip"));
		mkTr->setToolTip(QStringLiteral(
			"Slides the next clip back so the two overlap. The overlap IS the "
			"transition — drag either clip to change its length."));
		disableBecause(mkTr, !locked && nextClip >= 0 && !already,
			       locked ? lockedWhy
			       : already ? QStringLiteral("The next clip already overlaps this one; that "
							  "overlap is the transition. Drag either clip to "
							  "change its length.")
					: QStringLiteral("There is no clip after this one on its lane. Put "
							 "the next clip on the same lane, then make the "
							 "transition."));
	}
	QAction *mute = audio->addAction(model_.tracks[track].muted ? QStringLiteral("Unmute track")
								 : QStringLiteral("Mute track"));
	// Sounds for events. On a picture clip: a sound for this one, or a rule
	// for every clip of its kind. Right-clicked inside an overlap, the
	// transition gets the same pair. On a clip a rule made: the rules, since
	// that clip is not the user's to edit.
	// Tags: tick on and off. With several clips selected (and this one among
	// them) the tick applies to all of them; a partly-tagged selection shows
	// the tag unticked, and ticking it tags the rest.
	QVector<QPair<int, int>> tagTargets;
	if (inSel && sel.size() > 1)
		tagTargets = sel;
	else
		tagTargets = {{track, clip}};
	QMenu *tagMenu = nullptr;
	QAction *newTag = nullptr;
	if (menuClip.soundRule == 0) {
		tagMenu = new QMenu(tagTargets.size() > 1
					       ? QStringLiteral("Tags (%1 clips)").arg(tagTargets.size())
					       : QStringLiteral("Tags"), &menu);
		for (const TlTag &tg : model_.tags) {
			bool all = true;
			for (const auto &p : tagTargets)
				if (!model_.tracks[p.first].clips[p.second].hasTag(tg.id))
					all = false;
			QPixmap dot(12, 12);
			dot.fill(Qt::transparent);
			{
				QPainter dp(&dot);
				dp.setRenderHint(QPainter::Antialiasing);
				dp.setPen(Qt::NoPen);
				dp.setBrush(tg.color);
				dp.drawEllipse(1, 1, 10, 10);
			}
			QAction *a = tagMenu->addAction(QIcon(dot), tg.name);
			a->setCheckable(true);
			a->setChecked(all);
			a->setData(tg.id);
		}
		if (!model_.tags.isEmpty())
			tagMenu->addSeparator();
		newTag = tagMenu->addAction(QStringLiteral("New tag…"));
		if (locked)
			tagMenu->setEnabled(false);
	}
	QAction *sndThis = nullptr, *sndKind = nullptr, *sndTrThis = nullptr, *sndTrAll = nullptr;
	QAction *sndRules = nullptr;
	const bool onPicture = TimelineModel::isPictureKind(model_.tracks[track].kind);
	if (menuClip.soundRule == kSoundFromComponent) {
		QAction *why = audio->addAction(QStringLiteral("Placed by a Sound component"));
		disableBecause(why, false,
			       QStringLiteral("A Sound component on another clip placed this, and places it again "
					      "whenever that clip moves. Select that clip and edit its Sound "
					      "component in the inspector to change or remove it."));
	} else if (menuClip.soundRule > 0) {
		sndRules = audio->addAction(QStringLiteral("Sound rules…"));
		sndRules->setToolTip(QStringLiteral(
			"A sound rule placed this clip, and places it again whenever the timeline "
			"changes. Edit the rule to change the sound, its volume or timing."));
	} else if (onPicture && !isFx) {
		QMenu *snd = audio;
		snd->addSeparator();
		snd->addSection(QStringLiteral("Sound when this appears"));
		const TlSoundRule natural = SoundRules::ruleForClip(menuClip, true);
		sndThis = snd->addAction(QStringLiteral("For this clip only…"));
		sndThis->setToolTip(QStringLiteral("One audio clip, placed at this clip's start. Yours to move."));
		sndKind = snd->addAction(QStringLiteral("%1…").arg(SoundRules::triggerLabel(natural)));
		sndKind->setToolTip(QStringLiteral(
			"A rule: the sound is placed at every such clip, now and whenever one is added. "
			"See the Sounds tab in the inspector."));
		int outgoing = -1, incoming = -1;
		if (model_.tracks[track].overlapAt(atOutMs, &outgoing, &incoming) && incoming >= 0 &&
		    model_.tracks[track].clips[incoming].transition.enabled) {
			const TlClip &in = model_.tracks[track].clips[incoming];
			snd->addSeparator();
			sndTrThis = snd->addAction(QStringLiteral("%1…").arg(
				SoundRules::triggerLabel(SoundRules::ruleForTransition(in, true))));
			sndTrAll = snd->addAction(QStringLiteral("Every transition…"));
			sndTrThis->setData(incoming);
			sndTrAll->setData(incoming);
		}
		snd->setToolTipsVisible(true);
	}
	// Rhythm analysis reads the clicked media clip, even if its lane is muted
	// or locked: adding timeline markers does not change the clip itself.
	QAction *beats = nullptr;
	if (menuClip.type == TlClip::Type::Video && menuClip.sourceId > 0) {
		audio->addSeparator();
		beats = audio->addAction(QStringLiteral("Detect beats…"));
		beats->setObjectName(QStringLiteral("detectClipBeatsAction"));
		beats->setToolTip(QStringLiteral(
			"Find the rhythm in this clip's audio and review beat markers for snapping across the timeline."));
	}
	// With a selection that includes this clip, transcribe every selected
	// media clip into captions. Stills and effects have no soundtrack.
	QAction *subs = nullptr;
	if (menuClip.type == TlClip::Type::Video && menuClip.soundRule == 0 && menuClip.sourceId > 0) {
		subs = audio->addAction(inSel && sel.size() > 1
					      ? QStringLiteral("Generate subtitles for %1 clips…").arg(sel.size())
					      : QStringLiteral("Generate subtitles…"));
		subs->setToolTip(QStringLiteral("Transcribe what is said into caption clips above it."));
	}
	// A text-to-speech narration (TlClip::tts) and its captions: speak one
	// sentence again -- after editing a caption's words, or to get a better take.
	QAction *respeak = nullptr;
	if (menuClip.link != 0) {
		bool narrated = false;
		for (const auto &p : model_.linkedClips(menuClip.link))
			narrated = narrated || !model_.tracks[p.first].clips[p.second].tts.isEmpty();
		if (narrated) {
			respeak = audio->addAction(QStringLiteral("Re-speak this sentence…"));
			respeak->setToolTip(QStringLiteral(
				"A new take of just this sentence, in the same voice, with the captions' words as "
				"they are now (edit them first to change what is said). The rest of the narration "
				"moves to fit. Ctrl+Z brings the old take back."));
			disableBecause(respeak, !locked, lockedWhy);
		}
	}
	menu.addSeparator();
	// How long pictures and texts stay on screen: a few quick lengths and a
	// box for any other. Flat in Timing -- these menus have no submenus inside
	// their submenus.
	QVector<QAction *> imageTimeActs;
	QAction *imageTimeCustom = nullptr;
	const auto imageTimeClips = imageTimeTargets(track, clip);
	if (model_.tracks[track].kind == TlTrack::Kind::Video &&
	    (menuClip.type == TlClip::Type::Image || menuClip.type == TlClip::Type::Text)) {
		qint64 common = -1; // the length every target already has, if they share one
		for (const auto &p : imageTimeClips) {
			const qint64 d = model_.tracks[p.first].clips[p.second].outDurationMs();
			common = common < 0 ? d : (common == d ? d : 0);
		}
		const QString count = imageTimeClips.size() > 1
					      ? QStringLiteral("  (%1 clips)").arg(imageTimeClips.size())
					      : QString();
		const QString tip = QStringLiteral(
			"How long the selected images and texts stay on screen. Clips after them on the same "
			"track move along, so a slideshow stays back to back; linked clips move with them.");
		if (!timing->isEmpty())
			timing->addSeparator();
		for (const qint64 ms : {500, 1000, 2000, 3000, 5000}) {
			QAction *a = timing->addAction(
				QStringLiteral("Set image time: %1 s").arg(ms / 1000.0) + count);
			a->setData(ms);
			a->setCheckable(true);
			a->setChecked(common == ms);
			a->setToolTip(tip);
			disableBecause(a, !imageTimeClips.isEmpty(), lockedWhy);
			imageTimeActs.append(a);
		}
		imageTimeCustom = timing->addAction(QStringLiteral("Set image time: Custom…") + count);
		imageTimeCustom->setObjectName(QStringLiteral("setImageTimeCustomAction"));
		imageTimeCustom->setToolTip(tip);
		disableBecause(imageTimeCustom, !imageTimeClips.isEmpty(), lockedWhy);
	}
	for (QMenu *submenu : {timing, organize, tagMenu, audio, exports})
		if (submenu && !submenu->isEmpty()) {
			menu.addMenu(submenu);
			explainDisabled(submenu);
		}
	menu.addSeparator();
	QAction *del = menu.addAction(QStringLiteral("Delete clip"));
	disableBecause(del, !locked, lockedWhy);
	explainDisabled(&menu);
	QAction *chosen = menu.exec(globalPos);
	if (findMissing && chosen == findMissing) {
		emit locateSourceRequested(menuSource);
		return;
	}
	if (chosen && imageTimeActs.contains(chosen)) {
		setImageTime(imageTimeClips, chosen->data().toLongLong());
		return;
	}
	if (imageTimeCustom && chosen == imageTimeCustom) {
		QInputDialog dialog(this);
		dialog.setObjectName(QStringLiteral("setImageTimeDialog"));
		dialog.setWindowTitle(QStringLiteral("Set image time"));
		dialog.setInputMode(QInputDialog::DoubleInput);
		dialog.setLabelText(
			QStringLiteral("Seconds on screen for %1:\n"
				       "Later clips on the same track move along to stay back to back.")
				.arg(imageTimeClips.size() > 1 ? QStringLiteral("%1 clips").arg(imageTimeClips.size())
							      : QStringLiteral("this clip")));
		dialog.setDoubleDecimals(2);
		dialog.setDoubleRange(kMinImageTimeMs / 1000.0, kMaxImageTimeMs / 1000.0);
		dialog.setDoubleStep(0.5);
		dialog.setDoubleValue(menuClip.outDurationMs() / 1000.0);
		dialog.setOkButtonText(QStringLiteral("Set time"));
		if (dialog.exec() == QDialog::Accepted)
			setImageTime(imageTimeClips, qint64(std::llround(dialog.doubleValue() * 1000.0)));
		return;
	}
	if (setDuration && chosen == setDuration) {
		QInputDialog dialog(this);
		dialog.setObjectName(QStringLiteral("setClipDurationDialog"));
		dialog.setWindowTitle(QStringLiteral("Set selected clips' duration"));
		dialog.setInputMode(QInputDialog::DoubleInput);
		dialog.setLabelText(QStringLiteral(
			"Duration in seconds for %1 video clips:\n"
			"Maximum: %2 s (the shortest selected clip).\n"
			"Trim from the end; keep start times and playback speeds.")
					    .arg(videos.size())
					    .arg(durationLimit / 1000.0, 0, 'f', 3));
		dialog.setDoubleDecimals(3);
		dialog.setDoubleRange(kMinClipMs / 1000.0, durationLimit / 1000.0);
		dialog.setDoubleStep(0.1);
		dialog.setDoubleValue(durationLimit / 1000.0);
		dialog.setOkButtonText(QStringLiteral("Trim clips"));
		if (dialog.exec() == QDialog::Accepted)
			trimSelectedVideosToDuration(qint64(std::llround(dialog.doubleValue() * 1000.0)));
		return;
	}
	if (chosen == slip) {
		// The clip is the selection, alone: the Inspector shows what is being
		// slipped, and nothing else is carried along.
		selTrack_ = track;
		selClip_ = clip;
		selHeaderTrack_ = -1;
		extraSel_.clear();
		emit selectionChanged(selTrack_, selClip_);
		update();
		emit slipRequested(track, clip);
		return;
	}
	if (randomAct && chosen == randomAct) {
		TlClip &rc = model_.tracks[track].clips[clip];
		if (rc.isRandomClip())
			clip_variations::makeOrdinary(rc);
		else
			clip_variations::makeRandom(rc);
		extraSel_.clear();
		selTrack_ = track;
		selClip_ = clip;
		emit selectionChanged(selTrack_, selClip_);
		update();
		commitEdit();
		emit inspectClipRequested(); // the list of clips is in the Inspector
		return;
	}
	if (respeak && chosen == respeak) {
		emit respeakRequested(track, clip, atOutMs);
		return;
	}
	if (beats && chosen == beats) {
		emit beatsRequested(track, clip);
		return;
	}
	if (subs && chosen == subs) {
		if (!inSel) {
			extraSel_.clear();
			selTrack_ = track;
			selClip_ = clip;
			selTransition_ = false;
			emit selectionChanged(selTrack_, selClip_);
			update();
		}
		emit subtitlesRequested();
		return;
	}
	if (chosen && tagMenu && (chosen == newTag || (chosen->isCheckable() && tagMenu->actions().contains(chosen)))) {
		int id = chosen->data().toInt();
		bool on = chosen->isChecked();
		if (chosen == newTag) {
			bool okName = false;
			const QString name = QInputDialog::getText(this, QStringLiteral("New tag"),
								   QStringLiteral("Tag name:"), QLineEdit::Normal,
								   QString(), &okName);
			if (!okName || name.trimmed().isEmpty())
				return;
			id = model_.ensureTag(name, randomPastel());
			on = true;
		}
		for (const auto &p : tagTargets) {
			if (model_.tracks[p.first].locked)
				continue;
			model_.tracks[p.first].clips[p.second].setTag(id, on);
		}
		update();
		commitEdit();
		return;
	}
	if (chosen && (chosen == sndThis || chosen == sndKind)) {
		emit soundForClipRequested(track, clip, chosen == sndKind);
		return;
	}
	if (chosen && (chosen == sndTrThis || chosen == sndTrAll)) {
		emit soundForTransitionRequested(track, chosen->data().toInt(), chosen == sndTrThis);
		return;
	}
	if (sndRules && chosen == sndRules) {
		emit soundRulesRequested();
		return;
	}
	if (randomSel && chosen == randomSel) {
		emit randomizeSelectionRequested();
		return;
	}
	if (chosen == inspect) {
		emit inspectClipRequested();
		return;
	}
	if (chosen == exportSeparate) {
		emit exportClipsSeparatelyRequested();
		return;
	}
	if (chosen == exportSel) {
		emit exportRangeRequested(exportSpan.fromMs, exportSpan.toMs);
		return;
	}
	if (chosen == keys) {
		selTrack_ = track;
		selClip_ = clip;
		emit selectionChanged(selTrack_, selClip_);
		update();
		emit keyframeEditorRequested();
		return;
	}
	if (mkTr && chosen == mkTr) {
		makeTransitionWithNext(track, clip);
		return;
	}
	if (fxToggle && chosen == fxToggle) {
		TlClip &fc = model_.tracks[track].clips[clip];
		fc.fx.enabled = !fc.fx.enabled;
		update();
		commitEdit();
		return;
	}
	if (fxRename && chosen == fxRename) {
		TlClip &fc = model_.tracks[track].clips[clip];
		bool ok = false;
		const QString n = QInputDialog::getText(this, QStringLiteral("Rename effect"),
							QStringLiteral("Effect name:"),
							QLineEdit::Normal, effectClipLabel(fc), &ok)
					  .trimmed();
		if (!ok)
			return;
		// Blank falls back to the effect type's own name, so a clip is never
		// left nameless with no way back.
		fc.fx.name = n;
		update();
		commitEdit();
		return;
	}
	if (chosen == fitAll) {
		fitClipToTimeline(track, clip);
		return;
	}
	if (favorite && chosen == favorite) {
		toggleFavorite(track, clip);
		return;
	}
	if (mustInclude && chosen == mustInclude) {
		toggleSparkMark(track, clip, SparkMark::Must);
		return;
	}
	if (opener && chosen == opener) {
		toggleSparkMark(track, clip, SparkMark::Opener);
		return;
	}
	if (chosen == split) {
		splitClip(track, clip, atOutMs);
	} else if (autoSplit && chosen == autoSplit) {
		emit autoSplitRequested(track, clip);
	} else if (chosen == pasteInstance) {
		emit pasteInstanceRequested(atOutMs);
	} else if (independent && chosen == independent) {
		makeRandomClipIndependent(track, clip);
	} else if (unlinkAct && chosen == unlinkAct) {
		for (const auto &p : model_.linkedClips(menuClip.link))
			model_.tracks[p.first].clips[p.second].link = 0;
		update();
		commitEdit();
	} else if (linkAct && chosen == linkAct) {
		const int id = model_.nextLinkId();
		for (const auto &p : sel)
			model_.tracks[p.first].clips[p.second].link = id;
		update();
		commitEdit();
	} else if (chosen == dup) {
		TlClip copy = model_.tracks[track].clips[clip];
		copy.objectId = TlClip::nextObjectId();
		copy.randomClipFamily.clear();
		copy.outStartMs = copy.outEndMs();
		copy.link = 0; // a copy of one member is not a member
		copy.group = 0;
		model_.tracks[track].clips.insert(clip + 1, copy);
		extraSel_.clear(); // the insert moved the indices after it
		selClip_ = clip + 1;
		emit selectionChanged(track, selClip_);
		update();
		commitEdit();
	} else if (chosen == mute) {
		model_.tracks[track].muted = !model_.tracks[track].muted;
		update();
		commitEdit();
	} else if (chosen == del) {
		selTrack_ = track;
		selClip_ = clip;
		deleteSelected();
	}
}

} // namespace harpia
