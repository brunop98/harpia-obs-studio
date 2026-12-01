#include "UiText.hpp"

#include <QAbstractItemView>
#include <QAction>
#include <QApplication>
#include <QFont>
#include <QFontInfo>
#include <QFontMetricsF>
#include <QHelpEvent>
#include <QLocale>
#include <QMenu>
#include <QStringList>
#include <QTextDocument>
#include <QTextLayout>
#include <QToolTip>
#include <QWidget>

#include <algorithm>
#include <cmath>

namespace harpia {

namespace {

// Scale the body and tooltip fonts independently from the platform default.
constexpr double kBaseScale = 0.92;
constexpr double kTooltipScale = 0.96;

// Below this the text stops being smaller and starts being unreadable, and on
// a low-DPI display it turns to mush. Nothing derived here goes under it.
constexpr int kMinPx = 9;
constexpr int kToolTipTextWidth = 420;

class ToolTipWrapper : public QObject {
public:
	explicit ToolTipWrapper(QApplication &app) : QObject(&app) {}

protected:
	bool eventFilter(QObject *watched, QEvent *event) override
	{
		if (event->type() != QEvent::ToolTip)
			return false;
		auto *widget = qobject_cast<QWidget *>(watched);
		if (!widget)
			return false;

		const auto *help = static_cast<QHelpEvent *>(event);
		QString text = widget->toolTip();
		int duration = widget->toolTipDuration();
		QRect bounds;
		if (const auto *menu = qobject_cast<QMenu *>(widget); menu && menu->toolTipsVisible()) {
			if (QAction *action = menu->actionAt(help->pos())) {
				text = action->toolTip();
				// QAction can fall back to the action label. Let the menu
				// handle tooltips that match the label.
				if (text == action->iconText())
					return false;
				bounds = menu->actionGeometry(action);
				duration = -1;
			}
		} else if (const auto *view = qobject_cast<QAbstractItemView *>(widget->parentWidget());
			   view && view->viewport() == widget) {
			const QModelIndex index = view->indexAt(help->pos());
			const QString itemText = index.data(Qt::ToolTipRole).toString();
			if (!itemText.isEmpty()) {
				text = itemText;
				bounds = view->visualRect(index);
				duration = -1;
			}
		}

		const QString wrapped = wrappedToolTip(text, widget);
		if (wrapped == text)
			return false;

		QToolTip::showText(help->globalPos(), wrapped, widget, bounds, duration);
		event->accept();
		return true;
	}
};

QFont scaled(const QFont &f, double k)
{
	QFont out = f;
	// A font carries EITHER a point size or a pixel size; the other reads -1,
	// and setting the wrong one silently does nothing.
	if (f.pointSizeF() > 0.0)
		out.setPointSizeF(std::max(6.5, f.pointSizeF() * k));
	else if (f.pixelSize() > 0)
		out.setPixelSize(std::max(kMinPx, int(std::lround(f.pixelSize() * k))));
	return out;
}

} // namespace

void applyTextScale(QApplication &app)
{
	// Always scale from the font the platform gave us, never from whatever is
	// installed now — otherwise a second call (a settings screen re-applying,
	// say) would shrink the shrunken font and the UI would step down each time.
	static const QFont base = app.font();
	app.setFont(scaled(base, kBaseScale));
	// Scale the tooltip from the ORIGINAL base, not the shrunken one, so the two
	// scales stay independent — otherwise tooltips compound and vanish.
	QToolTip::setFont(scaled(base, kTooltipScale));
}

void installToolTipWrapping(QApplication &app)
{
	app.installEventFilter(new ToolTipWrapper(app));
}

QString wrappedToolTip(const QString &text, const QWidget *widget)
{
	if (text.isEmpty() || Qt::mightBeRichText(text))
		return text;

	const QFont font = QToolTip::font();
	const QFontMetricsF metrics(font, widget);
	QTextOption option;
	option.setWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);
	QStringList lines;
	for (const QString &paragraph : text.split(QLatin1Char('\n'))) {
		if (metrics.horizontalAdvance(paragraph) <= kToolTipTextWidth) {
			lines.append(paragraph);
			continue;
		}

		QTextLayout layout(paragraph, font, widget);
		layout.setTextOption(option);
		layout.beginLayout();
		for (QTextLine line = layout.createLine(); line.isValid(); line = layout.createLine()) {
			line.setLineWidth(kToolTipTextWidth);
			lines.append(paragraph.mid(line.textStart(), line.textLength()));
		}
		layout.endLayout();
	}

	return lines.join(QLatin1Char('\n'));
}

int uiTextPx(double scale)
{
	// QFontInfo, not QFont: the app font is usually specified in points, and a
	// stylesheet needs the pixel size the platform actually resolved it to.
	const int base = QFontInfo(QApplication::font()).pixelSize();
	return std::max(kMinPx, int(std::lround(base * scale)));
}

QString humanFileSize(qint64 bytes)
{
	if (bytes <= 0)
		return QStringLiteral("\u2014");
	// QLocale rather than hand-rolled arithmetic: it uses the reader's decimal
	// separator, and TraditionalFormat is the 1024-based "KB/MB/GB" Windows
	// Explorer shows. The three hand-rolled copies this replaces all wrote a
	// full stop regardless of locale, and one of them counted in 1000s.
	//
	// Two decimals below 10 MB: at one, "1.2 MB" hides the difference between a
	// 1.20 and a 1.29 estimate, which is exactly the range people compare.
	const int precision = bytes < 10LL * 1024 * 1024 ? 2 : 1;
	return QLocale().formattedDataSize(bytes, precision, QLocale::DataSizeTraditionalFormat);
}

} // namespace harpia
