#pragma once

#include <algorithm>
#include <cmath>
#include <limits>

// The Full-editing timeline as JSON — the project file's "tracks" array.
//
// Lives apart from the window so it can be tested directly: a dropped field
// here loses a user's work silently, and a round-trip check is the only way to
// know every one survives.
//
// Source ids are written and read VERBATIM. Remapping them onto the editor's
// own media pool is the caller's job, because only the caller knows how the
// project's `sources` array lines up with what is currently loaded.

#include "TextStyleJson.hpp"
#include "../component/BuiltinComponents.hpp"
#include "../component/ComponentJson.hpp"
#include "../component/TransformScriptComponent.hpp"
#include "TimelineModel.hpp"

#include <QJsonArray>
#include <QJsonObject>

namespace harpia {

// ---- Inverse Selection (Spotlight) -----------------------------------------
// Project-level, so it is written next to the tracks rather than on a clip.

inline QJsonObject spotPoseToJson(const SpotPose &p)
{
	QJsonObject o;
	o[QStringLiteral("cx")] = p.cx;
	o[QStringLiteral("cy")] = p.cy;
	o[QStringLiteral("w")] = p.w;
	o[QStringLiteral("h")] = p.h;
	o[QStringLiteral("rot")] = p.rotation;
	o[QStringLiteral("radius")] = p.radius;
	o[QStringLiteral("visible")] = p.visible;
	return o;
}

inline SpotPose spotPoseFromJson(const QJsonObject &o)
{
	SpotPose p;
	p.cx = o.value(QStringLiteral("cx")).toDouble(0.5);
	p.cy = o.value(QStringLiteral("cy")).toDouble(0.5);
	p.w = std::clamp(o.value(QStringLiteral("w")).toDouble(0.35), 0.001, 8.0);
	p.h = std::clamp(o.value(QStringLiteral("h")).toDouble(0.35), 0.001, 8.0);
	p.rotation = o.value(QStringLiteral("rot")).toDouble(0.0);
	p.radius = std::clamp(o.value(QStringLiteral("radius")).toDouble(0.08), 0.0, 0.5);
	p.visible = std::clamp(o.value(QStringLiteral("visible")).toDouble(1.0), 0.0, 1.0);
	return p;
}

inline QJsonObject spotlightToJson(const SpotlightSpec &s)
{
	QJsonObject o;
	o[QStringLiteral("enabled")] = s.enabled;
	o[QStringLiteral("invert")] = s.invert;
	o[QStringLiteral("dim")] = s.dimOpacity;
	o[QStringLiteral("color")] = s.dimColor.name(QColor::HexRgb);
	o[QStringLiteral("blur")] = s.blur;
	QJsonArray ms;
	for (const SpotMask &m : s.masks) {
		QJsonObject mo;
		mo[QStringLiteral("name")] = m.name;
		mo[QStringLiteral("shape")] = int(m.shape);
		mo[QStringLiteral("enabled")] = m.enabled;
		mo[QStringLiteral("pose")] = spotPoseToJson(m.pose);
		if (!m.keys.isEmpty()) {
			QJsonArray ks;
			for (const SpotKey &k : m.keys) {
				QJsonObject ko;
				ko[QStringLiteral("t")] = double(k.tMs);
				ko[QStringLiteral("pose")] = spotPoseToJson(k.pose);
				ko[QStringLiteral("ease")] = int(k.ease);
				// See the transform keys above: not gated on the ease,
				// or a tuned Bezier is lost the moment you switch away
				// from it to compare.
				if (k.bez1 != 0.42 || k.bez2 != 0.58) {
					ko[QStringLiteral("b1")] = k.bez1;
					ko[QStringLiteral("b2")] = k.bez2;
				}
				ks.append(ko);
			}
			mo[QStringLiteral("keys")] = ks;
		}
		ms.append(mo);
	}
	o[QStringLiteral("masks")] = ms;
	return o;
}

inline SpotlightSpec spotlightFromJson(const QJsonObject &o)
{
	SpotlightSpec s;
	s.enabled = o.value(QStringLiteral("enabled")).toBool(false);
	s.invert = o.value(QStringLiteral("invert")).toBool(false);
	s.dimOpacity = std::clamp(o.value(QStringLiteral("dim")).toDouble(0.65), 0.0, 1.0);
	const QColor c(o.value(QStringLiteral("color")).toString());
	if (c.isValid())
		s.dimColor = c;
	s.blur = std::clamp(o.value(QStringLiteral("blur")).toDouble(0.0), 0.0, 1.0);
	for (const QJsonValue &mv : o.value(QStringLiteral("masks")).toArray()) {
		const QJsonObject mo = mv.toObject();
		SpotMask m;
		m.name = mo.value(QStringLiteral("name")).toString();
		m.shape = spotShapeFromInt(mo.value(QStringLiteral("shape")).toInt(1));
		m.enabled = mo.value(QStringLiteral("enabled")).toBool(true);
		m.pose = spotPoseFromJson(mo.value(QStringLiteral("pose")).toObject());
		for (const QJsonValue &kv : mo.value(QStringLiteral("keys")).toArray()) {
			const QJsonObject ko = kv.toObject();
			SpotKey k;
			k.tMs = qint64(ko.value(QStringLiteral("t")).toDouble());
			k.pose = spotPoseFromJson(ko.value(QStringLiteral("pose")).toObject());
			k.ease = tlEaseFromInt(ko.value(QStringLiteral("ease")).toInt(3));
			k.bez1 = std::clamp(ko.value(QStringLiteral("b1")).toDouble(0.42), 0.0, 1.0);
			k.bez2 = std::clamp(ko.value(QStringLiteral("b2")).toDouble(0.58), 0.0, 1.0);
			m.keys.append(k);
		}
		std::stable_sort(m.keys.begin(), m.keys.end(),
				 [](const SpotKey &a, const SpotKey &b) { return a.tMs < b.tMs; });
		s.masks.append(m);
	}
	return s;
}



inline QJsonObject transitionToJson(const TlTransition &tr)
{
	return {{QStringLiteral("type"), int(tr.type)}, {QStringLiteral("enabled"), tr.enabled},
		{QStringLiteral("easeOut"), int(tr.easeOut)}, {QStringLiteral("easeIn"), int(tr.easeIn)},
		{QStringLiteral("reverse"), tr.reverse}, {QStringLiteral("softness"), tr.softness}};
}

inline TlTransition transitionFromJson(const QJsonObject &o)
{
	TlTransition tr;
	tr.type = transitionFromInt(o.value(QStringLiteral("type")).toInt());
	tr.enabled = o.value(QStringLiteral("enabled")).toBool(true);
	tr.easeOut = tlEaseFromInt(o.value(QStringLiteral("easeOut")).toInt());
	tr.easeIn = tlEaseFromInt(o.value(QStringLiteral("easeIn")).toInt());
	tr.reverse = o.value(QStringLiteral("reverse")).toBool();
	tr.softness = std::clamp(o.value(QStringLiteral("softness")).toDouble(), 0.0, 1.0);
	return tr;
}

inline QJsonObject projectDefaultsToJson(const TlProjectDefaults &defaults)
{
	QJsonObject o;
	if (defaults.textStyle)
		o.insert(QStringLiteral("text"), textStyleToJson(*defaults.textStyle));
	if (defaults.subtitleStyle)
		o.insert(QStringLiteral("subtitles"), textStyleToJson(*defaults.subtitleStyle));
	if (defaults.transition)
		o.insert(QStringLiteral("transition"), transitionToJson(*defaults.transition));
	if (defaults.transitionMs > 0)
		o.insert(QStringLiteral("transitionMs"), defaults.transitionMs);
	if (defaults.exportSettings)
		o.insert(QStringLiteral("export"), *defaults.exportSettings);
	return o;
}

inline TlProjectDefaults projectDefaultsFromJson(const QJsonObject &o)
{
	TlProjectDefaults defaults;
	if (const QJsonValue value = o.value(QStringLiteral("text")); value.isObject())
		applyTextStyleFromJson(value.toObject(), defaults.textStyle.emplace());
	if (const QJsonValue value = o.value(QStringLiteral("subtitles")); value.isObject())
		applyTextStyleFromJson(value.toObject(), defaults.subtitleStyle.emplace());
	if (const QJsonValue value = o.value(QStringLiteral("transition")); value.isObject())
		defaults.transition = transitionFromJson(value.toObject());
	defaults.transitionMs = std::clamp(o.value(QStringLiteral("transitionMs")).toInt(), 0, 10000);
	if (const QJsonValue value = o.value(QStringLiteral("export")); value.isObject())
		defaults.exportSettings = value.toObject();
	return defaults;
}

inline QJsonObject clipToJson(const TlClip &c)
{
	QJsonObject co;
	co[QStringLiteral("type")] = c.type == TlClip::Type::Text     ? QStringLiteral("text")
				     : c.type == TlClip::Type::Image  ? QStringLiteral("image")
				     : c.type == TlClip::Type::Effect ? QStringLiteral("effect")
								      : QStringLiteral("video");
	co[QStringLiteral("source")] = c.sourceId;
	co[QStringLiteral("srcStart")] = double(c.srcStartMs);
	co[QStringLiteral("srcEnd")] = double(c.srcEndMs);
	co[QStringLiteral("speed")] = c.speed;
	co[QStringLiteral("outStart")] = double(c.outStartMs);
	co[QStringLiteral("posX")] = c.posX;
	co[QStringLiteral("posY")] = c.posY;
	co[QStringLiteral("scale")] = c.scale;
	co[QStringLiteral("rotation")] = c.rotation;
	co[QStringLiteral("opacity")] = c.opacity;
	if (!c.crop.isNull()) {
		QJsonObject cr;
		cr[QStringLiteral("x")] = c.crop.x();
		cr[QStringLiteral("y")] = c.crop.y();
		cr[QStringLiteral("w")] = c.crop.width();
		cr[QStringLiteral("h")] = c.crop.height();
		co[QStringLiteral("crop")] = cr;
	}
	if (!c.keys.isEmpty()) {
		QJsonArray keyArr;
		for (const TlKeyframe &k : c.keys) {
			QJsonObject ko;
			ko[QStringLiteral("t")] = double(k.tMs);
			ko[QStringLiteral("posX")] = k.tf.posX;
			ko[QStringLiteral("posY")] = k.tf.posY;
			ko[QStringLiteral("scale")] = k.tf.scale;
			ko[QStringLiteral("rotation")] = k.tf.rotation;
			ko[QStringLiteral("opacity")] = k.tf.opacity;
			// Per-channel: which channels this key pins and how each leaves.
			// "ease" is still written as the old 0/1 flag so a project saved
			// here can still be opened by an older build.
			ko[QStringLiteral("ease")] =
				k.pos.ease == TlEase::Linear ? 0 : 1;
			QJsonArray chArr;
			for (int l = 0; l < kTlLaneCount; ++l) {
				const TlKeyChannel &ch = k.channel(l);
				QJsonObject cho;
				cho[QStringLiteral("on")] = ch.on;
				cho[QStringLiteral("ease")] = int(ch.ease);
				// Written whenever they are not the defaults, NOT only
				// while the ease is Bezier. Tuning a Bezier and then
				// flipping the ease to something else to compare is an
				// ordinary thing to do, and gating on the current ease
				// threw the handles away on save -- they came back as
				// 0.42/0.58 and the tuning was gone. Same rule the
				// component keys already use.
				if (ch.bez1 != 0.42 || ch.bez2 != 0.58) {
					cho[QStringLiteral("b1")] = ch.bez1;
					cho[QStringLiteral("b2")] = ch.bez2;
				}
				chArr.append(cho);
			}
			ko[QStringLiteral("chan")] = chArr;
			// The path leaving this key: only written when it is not the
			// plain straight line every older project has.
			if (k.curvedPath)
				ko[QStringLiteral("curved")] = true;
			if (k.handlesManual) {
				ko[QStringLiteral("hand")] = QJsonArray{k.inX, k.inY, k.outX, k.outY};
				if (k.handlesBroken)
					ko[QStringLiteral("broken")] = true;
			}
			keyArr.append(ko);
		}
		co[QStringLiteral("keys")] = keyArr;
	}
	// Only written when it differs from the default, so a project full of plain
	// cuts stays clean.
	if (c.transition != TlTransition())
		co[QStringLiteral("transition")] = transitionToJson(c.transition);
	if (c.type == TlClip::Type::Effect) {
		QJsonObject fo;
		fo[QStringLiteral("kind")] = int(c.fx.type);
		fo[QStringLiteral("name")] = c.fx.name;
		fo[QStringLiteral("enabled")] = c.fx.enabled;
		QJsonObject pv;
		for (auto it = c.fx.params.constBegin(); it != c.fx.params.constEnd(); ++it)
			pv[it.key()] = it.value();
		fo[QStringLiteral("params")] = pv;
		if (!c.fx.keys.isEmpty()) {
			QJsonArray ka;
			for (const FxKey &k : c.fx.keys) {
				QJsonObject ko;
				ko[QStringLiteral("t")] = double(k.tMs);
				QJsonObject kp;
				for (auto it = k.params.constBegin(); it != k.params.constEnd(); ++it)
					kp[it.key()] = it.value();
				ko[QStringLiteral("params")] = kp;
				ko[QStringLiteral("ease")] = int(k.ease);
				// Third instance of the same rule -- see the transform
				// channels and the spotlight keys above.
				if (k.bez1 != 0.42 || k.bez2 != 0.58) {
					ko[QStringLiteral("b1")] = k.bez1;
					ko[QStringLiteral("b2")] = k.bez2;
				}
				ka.append(ko);
			}
			fo[QStringLiteral("keys")] = ka;
		}
		if (c.fx.type == FxType::InverseSelection)
			fo[QStringLiteral("spot")] = spotlightToJson(c.fx.spot);
		co[QStringLiteral("fx")] = fo;
	}
	if (!c.components.isEmpty() || c.type == TlClip::Type::Effect)
		co[QStringLiteral("components")] =
			componentsToJson(c.components, ComponentRegistry::instance());
	if (!c.scripts.isEmpty()) {
		QJsonArray scArr;
		for (const TlScript &s : c.scripts) {
			QJsonObject sc;
			sc[QStringLiteral("name")] = s.name;
			QJsonObject sp;
			for (auto it = s.params.constBegin(); it != s.params.constEnd(); ++it)
				sp[it.key()] = it.value();
			sc[QStringLiteral("params")] = sp;
			scArr.append(sc);
		}
		co[QStringLiteral("scripts")] = scArr;
	}
	if (c.type == TlClip::Type::Text) {
		QJsonObject tx = textStyleToJson(c.text);
		tx[QStringLiteral("text")] = c.text.text; // the words travel with the clip
		if (!c.text.variations.isEmpty())
			tx[QStringLiteral("variations")] = QJsonArray::fromStringList(c.text.variations);
		// A plain caption can retain alternatives without participating in
		// variation exports. Older files omitted this flag, so the reader still
		// infers Random Text from alternatives only when the flag is absent.
		if (c.text.random || !c.text.variations.isEmpty())
			tx[QStringLiteral("random")] = c.text.random;
		if (!c.words.isEmpty()) {
			QJsonArray wa;
			for (const ClipWordTime &w : c.words) {
				QJsonObject wo;
				wo[QStringLiteral("w")] = w.text;
				wo[QStringLiteral("s")] = w.startMs;
				wo[QStringLiteral("e")] = w.endMs;
				wa.append(wo);
			}
			tx[QStringLiteral("words")] = wa; // spoken times, for the Subtitle component
		}
		co[QStringLiteral("textStyle")] = tx;
	} else {
		co[QStringLiteral("volume")] = c.volume;
		co[QStringLiteral("fadeIn")] = c.fadeInMs;
		co[QStringLiteral("fadeOut")] = c.fadeOutMs;
		co[QStringLiteral("fadeInCurve")] = int(c.fadeInCurve);
		co[QStringLiteral("fadeOutCurve")] = int(c.fadeOutCurve);
	}
	if (c.soundRule != 0)
		co[QStringLiteral("soundRule")] = c.soundRule;
	co[QStringLiteral("group")] = c.group;
	co[QStringLiteral("favorite")] = c.favorite;
	if (c.sparkMust)
		co[QStringLiteral("sparkMust")] = true;
	if (c.sparkOpener)
		co[QStringLiteral("sparkOpener")] = true;
	if (c.link != 0)
		co[QStringLiteral("link")] = c.link;
	if (!c.tts.isEmpty())
		co[QStringLiteral("tts")] = c.tts;
	if (c.isRandomClip()) {
		QJsonArray opts;
		for (int k = 0; k < c.clipOptions.size(); ++k) {
			const TlClipOption o = c.clipOptionAt(k); // the shown one as it plays now
			QJsonObject oo;
			oo[QStringLiteral("source")] = o.sourceId;
			oo[QStringLiteral("srcStart")] = double(o.srcStartMs);
			oo[QStringLiteral("offsetX")] = o.offsetX;
			oo[QStringLiteral("offsetY")] = o.offsetY;
			opts.append(oo);
		}
		co[QStringLiteral("clipOptions")] = opts;
		co[QStringLiteral("clipShown")] = c.clipShown;
		if (!c.randomClipFamily.isEmpty()) {
			co[QStringLiteral("randomClipFamily")] = c.randomClipFamily;
		}
	}
	if (!c.tags.isEmpty()) {
		QJsonArray ta;
		for (int id : c.tags)
			ta.append(id);
		co[QStringLiteral("tags")] = ta;
	}
	// `peaks` is deliberately absent: it is a waveform cache derived from the
	// source, rebuilt on load rather than stored.
	return co;
}

inline TlClip clipFromJson(const QJsonObject &co)
{
	TlClip c;
	const QString ct = co.value(QStringLiteral("type")).toString();
	c.type = (ct == QLatin1String("text"))     ? TlClip::Type::Text
		 : (ct == QLatin1String("image"))  ? TlClip::Type::Image
		 : (ct == QLatin1String("effect")) ? TlClip::Type::Effect
						   : TlClip::Type::Video;
	c.sourceId = co.value(QStringLiteral("source")).toInt(0);
	c.srcStartMs = qint64(co.value(QStringLiteral("srcStart")).toDouble());
	c.srcEndMs = qint64(co.value(QStringLiteral("srcEnd")).toDouble());
	c.speed = co.value(QStringLiteral("speed")).toDouble(1.0);
	c.outStartMs = qint64(co.value(QStringLiteral("outStart")).toDouble());
	c.soundRule = co.value(QStringLiteral("soundRule")).toInt(0);
	c.link = std::max(0, co.value(QStringLiteral("link")).toInt(0));
	c.group = std::max(0, co.value(QStringLiteral("group")).toInt(0));
	c.favorite = co.value(QStringLiteral("favorite")).toBool(false);
	c.sparkMust = co.value(QStringLiteral("sparkMust")).toBool(false);
	c.sparkOpener = co.value(QStringLiteral("sparkOpener")).toBool(false);
	c.tts = co.value(QStringLiteral("tts")).toString();
	for (const QJsonValue &ov : co.value(QStringLiteral("clipOptions")).toArray()) {
		const QJsonObject oo = ov.toObject();
		const double x = oo.value(QStringLiteral("offsetX")).toDouble(0.0);
		const double y = oo.value(QStringLiteral("offsetY")).toDouble(0.0);
		c.clipOptions.append({oo.value(QStringLiteral("source")).toInt(0),
				      qint64(oo.value(QStringLiteral("srcStart")).toDouble()),
				      std::isfinite(x) ? x : 0.0, std::isfinite(y) ? y : 0.0});
	}
	c.clipShown = c.clipOptions.isEmpty()
			      ? 0
			      : std::clamp(co.value(QStringLiteral("clipShown")).toInt(0), 0, int(c.clipOptions.size()) - 1);
	if (c.type == TlClip::Type::Video && c.isRandomClip()) {
		c.randomClipFamily = co.value(QStringLiteral("randomClipFamily")).toString();
	}
	for (const QJsonValue &tv : co.value(QStringLiteral("tags")).toArray())
		if (const int id = tv.toInt(0); id > 0 && !c.tags.contains(id))
			c.tags.append(id);
	c.posX = co.value(QStringLiteral("posX")).toDouble(0.5);
	c.posY = co.value(QStringLiteral("posY")).toDouble(0.5);
	c.scale = co.value(QStringLiteral("scale")).toDouble(1.0);
	c.rotation = co.value(QStringLiteral("rotation")).toDouble(0.0);
	c.opacity = co.value(QStringLiteral("opacity")).toDouble(1.0);
	if (co.contains(QStringLiteral("crop"))) {
		const QJsonObject cr = co.value(QStringLiteral("crop")).toObject();
		c.crop = QRect(cr.value(QStringLiteral("x")).toInt(),
			       cr.value(QStringLiteral("y")).toInt(),
			       cr.value(QStringLiteral("w")).toInt(),
			       cr.value(QStringLiteral("h")).toInt());
	}
	for (const QJsonValue &kv : co.value(QStringLiteral("keys")).toArray()) {
		const QJsonObject ko = kv.toObject();
		TlKeyframe k;
		k.tMs = qint64(ko.value(QStringLiteral("t")).toDouble());
		k.tf.posX = ko.value(QStringLiteral("posX")).toDouble(0.5);
		k.tf.posY = ko.value(QStringLiteral("posY")).toDouble(0.5);
		k.tf.scale = ko.value(QStringLiteral("scale")).toDouble(1.0);
		k.tf.rotation = ko.value(QStringLiteral("rotation")).toDouble(0.0);
		k.tf.opacity = ko.value(QStringLiteral("opacity")).toDouble(1.0);
		// A project written before per-channel keys has only the old 0/1 flag:
		// every channel is pinned by every key, which is exactly what it meant.
		const TlEase legacy = ko.value(QStringLiteral("ease")).toInt(1) == 0
					      ? TlEase::Linear
					      : TlEase::EaseInOut;
		for (int l = 0; l < kTlLaneCount; ++l) {
			k.channel(l).on = true;
			k.channel(l).ease = legacy;
		}
		const QJsonArray chArr = ko.value(QStringLiteral("chan")).toArray();
		for (int l = 0; l < kTlLaneCount && l < chArr.size(); ++l) {
			const QJsonObject cho = chArr[l].toObject();
			TlKeyChannel &ch = k.channel(l);
			ch.on = cho.value(QStringLiteral("on")).toBool(true);
			ch.ease = tlEaseFromInt(cho.value(QStringLiteral("ease")).toInt(int(legacy)));
			ch.bez1 = std::clamp(cho.value(QStringLiteral("b1")).toDouble(0.42), 0.0, 1.0);
			ch.bez2 = std::clamp(cho.value(QStringLiteral("b2")).toDouble(0.58), 0.0, 1.0);
		}
		k.curvedPath = ko.value(QStringLiteral("curved")).toBool(false);
		const QJsonArray hand = ko.value(QStringLiteral("hand")).toArray();
		if (hand.size() == 4) {
			k.handlesManual = true;
			k.inX = hand[0].toDouble();
			k.inY = hand[1].toDouble();
			k.outX = hand[2].toDouble();
			k.outY = hand[3].toDouble();
			k.handlesBroken = ko.value(QStringLiteral("broken")).toBool(false);
		}
		c.keys.append(k);
	}
	c.transition = transitionFromJson(co.value(QStringLiteral("transition")).toObject());
	if (c.type == TlClip::Type::Effect) {
		const QJsonObject fo = co.value(QStringLiteral("fx")).toObject();
		c.fx.type = fxTypeFromInt(fo.value(QStringLiteral("kind")).toInt(0));
		c.fx.name = fo.value(QStringLiteral("name")).toString();
		c.fx.enabled = fo.value(QStringLiteral("enabled")).toBool(true);
		// Start from the defaults so a parameter added to an effect after this
		// project was saved still has a sane value.
		c.fx.params = fxDefaults(c.fx.type);
		const QJsonObject pv = fo.value(QStringLiteral("params")).toObject();
		for (auto it = pv.constBegin(); it != pv.constEnd(); ++it)
			c.fx.params[it.key()] = it.value().toDouble();
		for (const QJsonValue &kv : fo.value(QStringLiteral("keys")).toArray()) {
			const QJsonObject ko = kv.toObject();
			FxKey k;
			k.tMs = qint64(ko.value(QStringLiteral("t")).toDouble());
			const QJsonObject kp = ko.value(QStringLiteral("params")).toObject();
			for (auto it = kp.constBegin(); it != kp.constEnd(); ++it)
				k.params[it.key()] = it.value().toDouble();
			k.ease = tlEaseFromInt(ko.value(QStringLiteral("ease")).toInt(3));
			k.bez1 = std::clamp(ko.value(QStringLiteral("b1")).toDouble(0.42), 0.0, 1.0);
			k.bez2 = std::clamp(ko.value(QStringLiteral("b2")).toDouble(0.58), 0.0, 1.0);
			c.fx.keys.append(k);
		}
		std::stable_sort(c.fx.keys.begin(), c.fx.keys.end(),
				 [](const FxKey &a, const FxKey &b) { return a.tMs < b.tMs; });
		if (c.fx.type == FxType::InverseSelection)
			c.fx.spot = spotlightFromJson(fo.value(QStringLiteral("spot")).toObject());
	}
	c.components = componentsFromJson(co.value(QStringLiteral("components")).toArray(),
					  ComponentRegistry::instance());

	// Migration: effects used to be a single `fx` object on the clip. Turn one
	// into the component that replaced it, keyframes and all, so a project made
	// before the port opens with its grade intact and saves back in the new
	// shape. Only when there are no components yet — a project already migrated
	// still carries `fx` for the older readers, and converting it twice would
	// double the effect.
	// Effect clips only. Guarding on co.contains("fx") alone was wrong: the fx
	// block is not even PARSED for other clip types, so a stray key on a video
	// clip would have produced a spurious Brightness out of default values.
	if (c.type == TlClip::Type::Effect && !co.contains(QStringLiteral("components")) && c.components.isEmpty() &&
	    c.fx.type != FxType::InverseSelection && co.contains(QStringLiteral("fx"))) {
		ComponentInstance ci;
		ci.typeId = effectComponentId(c.fx.type);
		ci.instanceId = QStringLiteral("fx");
		ci.enabled = c.fx.enabled;
		for (auto it = c.fx.params.cbegin(); it != c.fx.params.cend(); ++it)
			ci.props.insert(it.key(), it.value());
		for (const FxKey &k : c.fx.keys)
			for (auto it = k.params.cbegin(); it != k.params.cend(); ++it) {
				PropKey pk;
				pk.tMs = k.tMs;
				pk.v = it.value();
				// The key's easing too: both key types ease the stretch that
				// LEAVES the key, so it carries over as it is. Dropping it
				// turned every eased effect key of an older project into the
				// default ease-in-out.
				pk.ease = k.ease;
				pk.bez1 = k.bez1;
				pk.bez2 = k.bez2;
				ci.keys[it.key()].append(pk);
			}
		for (auto it = ci.keys.begin(); it != ci.keys.end(); ++it)
			std::sort(it->begin(), it->end(),
				  [](const PropKey &a, const PropKey &b) { return a.tMs < b.tMs; });
		if (ComponentRegistry::instance().find(ci.typeId))
			c.components.append(ci);
	}

	// Scripts became a stack; projects written before that carry a single
	// "script" object, which reads as a one-entry stack.
	const auto readScript = [](const QJsonObject &sc) {
		TlScript s;
		s.name = sc.value(QStringLiteral("name")).toString();
		const QJsonObject sp = sc.value(QStringLiteral("params")).toObject();
		for (auto it = sp.constBegin(); it != sp.constEnd(); ++it)
			s.params[it.key()] = it.value().toDouble();
		return s;
	};
	if (co.contains(QStringLiteral("scripts"))) {
		for (const QJsonValue &sv : co.value(QStringLiteral("scripts")).toArray()) {
			const TlScript s = readScript(sv.toObject());
			if (!s.name.isEmpty())
				c.scripts.append(s);
		}
	} else if (co.contains(QStringLiteral("script"))) {
		const TlScript s = readScript(co.value(QStringLiteral("script")).toObject());
		if (!s.name.isEmpty())
			c.scripts.append(s);
	}

	// Migration: a transform script used to be an entry in the clip's own
	// `scripts` list. Each becomes the component that replaced it, in the same
	// order -- which is the order they ran in, and now the order they sit in the
	// component list. Only when there are no components yet, for the same reason
	// the fx migration above checks: a project already migrated still carries
	// `scripts` for the older readers, and converting it twice would apply every
	// script twice.
	//
	// A script whose file is gone registers no type, so it is skipped rather
	// than added as a component nothing can render. The `scripts` list keeps it
	// either way, so putting the file back and reopening restores it.
	if (c.components.isEmpty() && !c.scripts.isEmpty()) {
		int n = 0;
		for (const TlScript &sc : c.scripts) {
			ComponentInstance ci;
			ci.typeId = transformScriptComponentId(sc.name);
			if (!ComponentRegistry::instance().find(ci.typeId))
				continue;
			ci.instanceId = QStringLiteral("script%1").arg(n++);
			for (auto it = sc.params.cbegin(); it != sc.params.cend(); ++it)
				ci.props.insert(it.key(), it.value());
			c.components.append(ci);
		}
	}
	if (c.type == TlClip::Type::Text) {
		const QJsonObject tx = co.value(QStringLiteral("textStyle")).toObject();
		applyTextStyleFromJson(tx, c.text);
		c.text.text = tx.value(QStringLiteral("text")).toString();
		c.text.variations.clear();
		for (const QJsonValue &vv : tx.value(QStringLiteral("variations")).toArray())
			c.text.variations << vv.toString();
		// Projects from before the two kinds existed: a caption with
		// variations was the random kind.
		c.text.random = tx.value(QStringLiteral("random")).toBool(!c.text.variations.isEmpty());
		for (const QJsonValue &wv : tx.value(QStringLiteral("words")).toArray()) {
			const QJsonObject wo = wv.toObject();
			ClipWordTime w;
			w.text = wo.value(QStringLiteral("w")).toString();
			w.startMs = qint64(wo.value(QStringLiteral("s")).toDouble());
			w.endMs = qint64(wo.value(QStringLiteral("e")).toDouble());
			c.words.append(w);
		}
	} else {
		c.volume = co.value(QStringLiteral("volume")).toDouble(1.0);
		c.fadeInMs = co.value(QStringLiteral("fadeIn")).toInt(15);
		c.fadeOutMs = co.value(QStringLiteral("fadeOut")).toInt(15);
		// Older projects have no curve, and an out-of-range one is not trusted;
		// both fall back to a straight line.
		c.fadeInCurve = fadeCurveFromInt(co.value(QStringLiteral("fadeInCurve")).toInt(0));
		c.fadeOutCurve = fadeCurveFromInt(co.value(QStringLiteral("fadeOutCurve")).toInt(0));
	}
	return c;
}

inline QJsonObject trackToJson(const TlTrack &t)
{
	QJsonObject to;
	to[QStringLiteral("kind")] = t.kind == TlTrack::Kind::Effect ? QStringLiteral("effect")
			     : t.kind == TlTrack::Kind::Video   ? QStringLiteral("video")
								    : QStringLiteral("audio");
	to[QStringLiteral("name")] = t.name;
	to[QStringLiteral("muted")] = t.muted;
	to[QStringLiteral("hidden")] = t.hidden;
	to[QStringLiteral("locked")] = t.locked;
	to[QStringLiteral("ripple")] = t.ripple;
	to[QStringLiteral("rippleSpeed")] = t.rippleSpeed;
	to[QStringLiteral("solo")] = t.solo;
	to[QStringLiteral("gain")] = t.gain;
	to[QStringLiteral("color")] = t.color.name(QColor::HexRgb);
	if (t.autoSounds)
		to[QStringLiteral("autoSounds")] = true;
	QJsonArray clipArr;
	for (const TlClip &c : t.clips)
		clipArr.append(clipToJson(c));
	to[QStringLiteral("clips")] = clipArr;
	return to;
}

inline TlTrack trackFromJson(const QJsonObject &to)
{
	TlTrack t;
	const QString kindStr = to.value(QStringLiteral("kind")).toString();
	t.kind = (kindStr == QLatin1String("audio"))    ? TlTrack::Kind::Audio
		 : (kindStr == QLatin1String("effect")) ? TlTrack::Kind::Effect
							: TlTrack::Kind::Video;
	t.name = to.value(QStringLiteral("name")).toString();
	t.muted = to.value(QStringLiteral("muted")).toBool(false);
	t.hidden = to.value(QStringLiteral("hidden")).toBool(false);
	t.locked = to.value(QStringLiteral("locked")).toBool(false);
	t.ripple = to.value(QStringLiteral("ripple")).toBool(false);
	t.rippleSpeed = to.value(QStringLiteral("rippleSpeed")).toBool(false);
	t.solo = to.value(QStringLiteral("solo")).toBool(false);
	// Older projects have no gain: unity, which is what they were mixed at.
	t.gain = std::clamp(to.value(QStringLiteral("gain")).toDouble(1.0), 0.0, 2.0);
	if (const QColor tc(to.value(QStringLiteral("color")).toString()); tc.isValid())
		t.color = tc;
	t.autoSounds = to.value(QStringLiteral("autoSounds")).toBool(false);
	for (const QJsonValue &cv : to.value(QStringLiteral("clips")).toArray())
		t.clips.append(clipFromJson(cv.toObject()));
	return t;
}

// A sound rule (see TlSoundRule). `source` is a media-pool id, remapped on
// load the same way a clip's is.
inline QJsonObject soundRuleToJson(const TlSoundRule &r)
{
	QJsonObject o;
	o[QStringLiteral("id")] = r.id;
	o[QStringLiteral("enabled")] = r.enabled;
	o[QStringLiteral("trigger")] = int(r.trigger);
	o[QStringLiteral("transitionType")] = r.transitionType;
	if (!r.componentId.isEmpty())
		o[QStringLiteral("component")] = r.componentId;
	if (r.tagId > 0)
		o[QStringLiteral("tag")] = r.tagId;
	o[QStringLiteral("lane")] = r.lane;
	o[QStringLiteral("source")] = r.sourceId;
	o[QStringLiteral("name")] = r.soundName;
	o[QStringLiteral("volume")] = r.volume;
	o[QStringLiteral("offsetMs")] = r.offsetMs;
	o[QStringLiteral("maxMs")] = r.maxMs;
	return o;
}

inline TlSoundRule soundRuleFromJson(const QJsonObject &o)
{
	TlSoundRule r;
	r.id = o.value(QStringLiteral("id")).toInt(0);
	r.enabled = o.value(QStringLiteral("enabled")).toBool(true);
	const int tr = o.value(QStringLiteral("trigger")).toInt(0);
	r.trigger = (tr >= 0 && tr < int(TlSoundRule::Trigger::Count)) ? TlSoundRule::Trigger(tr)
									 : TlSoundRule::Trigger::AnyTransition;
	r.transitionType = o.value(QStringLiteral("transitionType")).toInt(0);
	r.componentId = o.value(QStringLiteral("component")).toString();
	r.tagId = o.value(QStringLiteral("tag")).toInt(0);
	r.lane = o.value(QStringLiteral("lane")).toInt(-1);
	r.sourceId = o.value(QStringLiteral("source")).toInt(0);
	r.soundName = o.value(QStringLiteral("name")).toString();
	r.volume = std::clamp(o.value(QStringLiteral("volume")).toDouble(1.0), 0.0, 2.0);
	r.offsetMs = o.value(QStringLiteral("offsetMs")).toInt(0);
	r.maxMs = std::max(0, o.value(QStringLiteral("maxMs")).toInt(0));
	return r;
}


inline QJsonObject tagToJson(const TlTag &t)
{
	QJsonObject o;
	o[QStringLiteral("id")] = t.id;
	o[QStringLiteral("name")] = t.name;
	o[QStringLiteral("color")] = t.color.name(QColor::HexRgb);
	return o;
}

inline TlTag tagFromJson(const QJsonObject &o)
{
	TlTag t;
	t.id = o.value(QStringLiteral("id")).toInt(0);
	t.name = o.value(QStringLiteral("name")).toString();
	if (const QColor c(o.value(QStringLiteral("color")).toString()); c.isValid())
		t.color = c;
	return t;
}

// The timeline's part of a project file: tracks, markers, sound rules and
// tags, written into / read from the project's root object. Source ids are
// left as they are in the file -- the window maps them onto its media pool
// afterwards, because that depends on which files this machine has.
//
// Here rather than inline in the window so the exact code that saves and
// opens projects is the code the round-trip test runs.
inline void timelineToProject(const TimelineModel &m, QJsonObject &root)
{
	// Callers may reuse a root while editing: removed metadata must stay removed.
	if (m.backgroundColor == Qt::black)
		root.remove(QStringLiteral("backgroundColor"));
	else
		root[QStringLiteral("backgroundColor")] = m.backgroundColor.name();
	const QJsonObject defaults = projectDefaultsToJson(m.defaults);
	if (defaults.isEmpty())
		root.remove(QStringLiteral("projectDefaults"));
	else
		root.insert(QStringLiteral("projectDefaults"), defaults);
	root.remove(QStringLiteral("markers"));
	root.remove(QStringLiteral("markerLabels"));
	root.remove(QStringLiteral("videoEndMs"));
	root.remove(QStringLiteral("tracks"));
	root.remove(QStringLiteral("tags"));
	root.remove(QStringLiteral("soundRules"));
	root.remove(QStringLiteral("spark"));
	// Tags and sound rules count too: a project set up before any clip is on
	// it keeps its tag list.
	if (m.tracks.isEmpty() && m.tags.isEmpty() && m.soundRules.isEmpty() && m.markers.isEmpty() &&
	    !m.hasVideoEnd() && m.spark.isDefault())
		return;
	QJsonArray trackArr;
	for (const TlTrack &t : m.tracks)
		trackArr.append(trackToJson(t));
	root[QStringLiteral("tracks")] = trackArr;
	if (!m.markers.isEmpty()) {
		QJsonArray mk;
		for (const qint64 v : m.markers)
			mk.append(double(v));
		root[QStringLiteral("markers")] = mk;
		QJsonObject labels;
		for (auto it = m.markerLabels.cbegin(); it != m.markerLabels.cend(); ++it)
			if (m.markers.contains(it.key()) && !it.value().trimmed().isEmpty())
				labels[QString::number(it.key())] = it.value();
		if (!labels.isEmpty())
			root[QStringLiteral("markerLabels")] = labels;
	}
	if (m.hasVideoEnd())
		root[QStringLiteral("videoEndMs")] = double(m.videoEndMs);
	if (!m.soundRules.isEmpty()) {
		QJsonArray sr;
		for (const TlSoundRule &r : m.soundRules)
			sr.append(soundRuleToJson(r));
		root[QStringLiteral("soundRules")] = sr;
	}
	if (!m.tags.isEmpty()) {
		QJsonArray ta;
		for (const TlTag &t : m.tags)
			ta.append(tagToJson(t));
		root[QStringLiteral("tags")] = ta;
	}
	if (!m.spark.isDefault()) {
		QJsonObject sp;
		sp[QStringLiteral("favoritesMin")] = m.spark.favoritesMin;
		sp[QStringLiteral("favoritesMax")] = m.spark.favoritesMax;
		sp[QStringLiteral("placement")] = int(m.spark.placement);
		root[QStringLiteral("spark")] = sp;
	}
	root[QStringLiteral("harpiaProject")] = 3; // timelines need a v3 reader
}

inline TimelineModel timelineFromProject(const QJsonObject &root)
{
	TimelineModel m;
	m.defaults = projectDefaultsFromJson(root.value(QStringLiteral("projectDefaults")).toObject());
	const QColor background(root.value(QStringLiteral("backgroundColor")).toString());
	if (background.isValid() && background.alpha() == 255)
		m.backgroundColor = background;
	const auto markerTime = [](const QJsonValue &value, qint64 *time) {
		if (!value.isDouble())
			return false;
		const double number = value.toDouble();
		if (!std::isfinite(number) || number < 0.0 ||
		    number >= double(std::numeric_limits<qint64>::max()) || std::floor(number) != number)
			return false;
		*time = qint64(number);
		return true;
	};
	for (const QJsonValue mv : root.value(QStringLiteral("markers")).toArray()) {
		qint64 time = 0;
		if (markerTime(mv, &time))
			m.markers.append(time);
	}
	std::sort(m.markers.begin(), m.markers.end());
	m.markers.erase(std::unique(m.markers.begin(), m.markers.end()), m.markers.end());
	const QJsonObject labels = root.value(QStringLiteral("markerLabels")).toObject();
	for (auto it = labels.begin(); it != labels.end(); ++it) {
		bool valid = false;
		const qint64 time = it.key().toLongLong(&valid);
		if (valid && time >= 0 && m.markers.contains(time) && it.value().isString()) {
			const QString label = it.value().toString();
			if (!label.trimmed().isEmpty())
				m.markerLabels.insert(time, label);
		}
	}
	qint64 end = 0;
	if (markerTime(root.value(QStringLiteral("videoEndMs")), &end) && end > 0)
		m.videoEndMs = end;
	for (const QJsonValue &tv : root.value(QStringLiteral("tracks")).toArray())
		m.tracks.append(trackFromJson(tv.toObject()));
	for (const QJsonValue &tv : root.value(QStringLiteral("tags")).toArray()) {
		const TlTag t = tagFromJson(tv.toObject());
		if (t.id > 0 && !t.name.isEmpty() && !m.tag(t.id))
			m.tags.append(t);
	}
	for (const QJsonValue &rv : root.value(QStringLiteral("soundRules")).toArray()) {
		const TlSoundRule r = soundRuleFromJson(rv.toObject());
		if (r.id > 0)
			m.soundRules.append(r);
	}
	const QJsonObject sp = root.value(QStringLiteral("spark")).toObject();
	m.spark.favoritesMin = std::max(-1, sp.value(QStringLiteral("favoritesMin")).toInt(-1));
	m.spark.favoritesMax = std::max(-1, sp.value(QStringLiteral("favoritesMax")).toInt(-1));
	const int placement = sp.value(QStringLiteral("placement")).toInt(0);
	m.spark.placement = placement == 1   ? TlSparkSettings::Placement::Spread
			    : placement == 2 ? TlSparkSettings::Placement::Ends
			    : placement == 3 ? TlSparkSettings::Placement::Random
					     : TlSparkSettings::Placement::First;
	return m;
}

} // namespace harpia
