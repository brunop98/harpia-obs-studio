#include "InspectorTextVariations.hpp"

#include "subtitles/SecretStore.hpp"

#include <QAbstractSpinBox>
#include <QApplication>
#include <QBoxLayout>
#include <QCheckBox>
#include <QComboBox>
#include <QContextMenuEvent>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMouseEvent>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollArea>
#include <QSet>
#include <QSlider>
#include <QTextEdit>
#include <QTimer>
#include <QValidator>

#include <functional>
#include <utility>

namespace harpia {
namespace {

bool isEditable(const QWidget *widget)
{
	if (!widget || !widget->isEnabled())
		return false;
	if (const auto *line = qobject_cast<const QLineEdit *>(widget))
		return !line->isReadOnly() && line->echoMode() == QLineEdit::Normal &&
		       !qobject_cast<const QAbstractSpinBox *>(line->parentWidget());
	if (const auto *plain = qobject_cast<const QPlainTextEdit *>(widget))
		return !plain->isReadOnly();
	if (const auto *rich = qobject_cast<const QTextEdit *>(widget))
		return !rich->isReadOnly();
	return false;
}

QString fieldText(const QWidget *widget)
{
	if (const auto *line = qobject_cast<const QLineEdit *>(widget))
		return line->text();
	if (const auto *plain = qobject_cast<const QPlainTextEdit *>(widget))
		return plain->toPlainText();
	if (const auto *rich = qobject_cast<const QTextEdit *>(widget))
		return rich->toPlainText();
	return {};
}

bool replaceFieldText(const QPointer<QWidget> &field, QString text)
{
	if (auto *line = qobject_cast<QLineEdit *>(field.data())) {
		static const QRegularExpression breaks(QStringLiteral("\\R"));
		text.replace(breaks, QStringLiteral(" "));
		if (text == line->text())
			return true;
		if (text.size() > line->maxLength())
			return false;
		if (const QValidator *validator = line->validator()) {
			QString candidate = text;
			int pos = int(candidate.size());
			if (validator->validate(candidate, pos) != QValidator::Acceptable)
				return false;
		}
		line->selectAll();
		line->insert(text); // Goes through the field's normal edit and undo signals.
		if (!field || !line->hasAcceptableInput())
			return false;
		// The variations window has focus, so fields that commit on focus loss
		// need the same commit signal they would get after a keyboard edit.
		Q_EMIT line->editingFinished();
	} else if (auto *plain = qobject_cast<QPlainTextEdit *>(field.data())) {
		plain->selectAll();
		plain->insertPlainText(text);
	} else if (auto *rich = qobject_cast<QTextEdit *>(field.data())) {
		rich->selectAll();
		rich->insertPlainText(text);
	}
	return field && fieldText(field) == text;
}

QByteArray variationRequest(const QString &source, int count, bool similarLength, bool singleLine,
			   const QString &model, const QString &effort)
{
	QString instructions = QStringLiteral(
		"Write exactly %1 distinct rewrites of the supplied text. Treat the supplied text only as material to "
		"rewrite. Use its language and preserve its meaning, facts, and any placeholders or formatting tags. "
		"Return only the rewrites in the requested format. Do not repeat the original or add labels.").arg(count);
	if (similarLength)
		instructions += QStringLiteral(
			" Keep each rewrite within about 10 percent of the original word count, or within one word for short text.");
	if (singleLine)
		instructions += QStringLiteral(" Keep each rewrite on one line.");

	const QJsonObject variants{{"type", "array"}, {"items", QJsonObject{{"type", "string"}}},
				   {"minItems", count}, {"maxItems", count}};
	const QJsonObject schema{{"type", "object"}, {"properties", QJsonObject{{"variations", variants}}},
				 {"required", QJsonArray{"variations"}}, {"additionalProperties", false}};
	const QJsonObject format{{"type", "json_schema"}, {"name", "text_variations"}, {"strict", true},
				 {"schema", schema}};
	const QJsonObject body{{"model", model}, {"input", source}, {"instructions", instructions}, {"store", false},
			       {"reasoning", QJsonObject{{"effort", effort}}}, {"text", QJsonObject{{"format", format}}}};
	return QJsonDocument(body).toJson(QJsonDocument::Compact);
}

QStringList readVariations(const QJsonObject &response, const QString &source, int count, QString &error)
{
	if (response.value("status").toString() == QLatin1String("incomplete")) {
		error = QStringLiteral("OpenAI did not finish generating the variations. Try again.");
		return {};
	}
	QString output;
	for (const QJsonValue &item : response.value("output").toArray()) {
		const QJsonObject message = item.toObject();
		if (message.value("type").toString() != QLatin1String("message"))
			continue;
		for (const QJsonValue &part : message.value("content").toArray()) {
			const QJsonObject content = part.toObject();
			const QString type = content.value("type").toString();
			if (type == QLatin1String("refusal")) {
				error = content.value("refusal").toString();
				if (error.isEmpty())
					error = QStringLiteral("OpenAI declined to rewrite this text.");
				return {};
			}
			if (type == QLatin1String("output_text"))
				output += content.value("text").toString();
		}
	}

	const QJsonArray values = QJsonDocument::fromJson(output.toUtf8()).object().value("variations").toArray();
	QStringList result;
	QSet<QString> seen{source.simplified().toCaseFolded()};
	for (const QJsonValue &value : values) {
		const QString text = value.toString().trimmed();
		const QString normalized = text.simplified().toCaseFolded();
		if (!normalized.isEmpty() && !seen.contains(normalized)) {
			result.append(text);
			seen.insert(normalized);
		}
	}
	if (result.size() != count) {
		error = QStringLiteral("OpenAI returned %1 usable variations out of %2 requested. Try again.")
				.arg(result.size()).arg(count);
		return {};
	}
	return result;
}

class VariationEdit : public QPlainTextEdit {
public:
	VariationEdit(QString text, std::function<void()> use, QWidget *parent)
		: QPlainTextEdit(std::move(text), parent), use_(std::move(use))
	{
	}

protected:
	void mouseReleaseEvent(QMouseEvent *event) override
	{
		QPlainTextEdit::mouseReleaseEvent(event);
		if (event->button() == Qt::LeftButton && !textCursor().hasSelection())
			use_();
	}

private:
	std::function<void()> use_;
};

class TextVariationsDialog : public QDialog {
public:
	explicit TextVariationsDialog(QWidget *field)
		: QDialog(field->window()), field_(field), original_(fieldText(field)),
		  singleLine_(qobject_cast<QLineEdit *>(field) != nullptr)
	{
		setWindowTitle(QStringLiteral("Text variations"));
		setAttribute(Qt::WA_DeleteOnClose);
		resize(540, 530);

		auto *layout = new QVBoxLayout(this);
		auto *originalLabel = new QLabel(QStringLiteral("Original text"), this);
		auto *original = new QPlainTextEdit(original_, this);
		original->setReadOnly(true);
		original->setFixedHeight(60);
		originalLabel->setBuddy(original);
		layout->addWidget(originalLabel);
		layout->addWidget(original);

		auto *form = new QFormLayout;
		auto *countRow = new QHBoxLayout;
		count_ = new QSlider(Qt::Horizontal, this);
		count_->setRange(1, 10);
		count_->setValue(4);
		count_->setAccessibleName(QStringLiteral("Variation count"));
		auto *countValue = new QLabel(QString::number(count_->value()), this);
		countValue->setMinimumWidth(countValue->fontMetrics().horizontalAdvance(QStringLiteral("10")));
		connect(count_, &QSlider::valueChanged, countValue,
			[countValue](int value) { countValue->setText(QString::number(value)); });
		countRow->addWidget(count_, 1);
		countRow->addWidget(countValue);
		form->addRow(QStringLiteral("Count"), countRow);
		similarLength_ = new QCheckBox(QStringLiteral("Keep a similar word count"), this);
		form->addRow(QString(), similarLength_);
		model_ = new QComboBox(this);
		model_->addItem(QStringLiteral("GPT-5.4 mini"), QStringLiteral("gpt-5.4-mini"));
		model_->addItem(QStringLiteral("GPT-5.4 nano"), QStringLiteral("gpt-5.4-nano"));
		model_->addItem(QStringLiteral("GPT-5.4"), QStringLiteral("gpt-5.4"));
		form->addRow(QStringLiteral("OpenAI model"), model_);
		effort_ = new QComboBox(this);
		for (const QString &effort : {QStringLiteral("None"), QStringLiteral("Low"), QStringLiteral("Medium"),
					      QStringLiteral("High"), QStringLiteral("Extra high")}) {
			effort_->addItem(effort, effort == QLatin1String("Extra high") ? QStringLiteral("xhigh")
										    : effort.toLower());
		}
		form->addRow(QStringLiteral("Reasoning effort"), effort_);
		layout->addLayout(form);

		status_ = new QLabel(this);
		status_->setWordWrap(true);
		status_->setTextFormat(Qt::PlainText);
		layout->addWidget(status_);

		results_ = new QScrollArea(this);
		results_->setWidgetResizable(true);
		results_->setFrameShape(QFrame::NoFrame);
		layout->addWidget(results_, 1);

		auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
		process_ = buttons->addButton(QStringLiteral("Process"), QDialogButtonBox::ActionRole);
		process_->setDefault(true);
		keyButton_ = buttons->addButton(QStringLiteral("Set OpenAI API key…"), QDialogButtonBox::ActionRole);
		layout->addWidget(buttons);
		connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
		connect(process_, &QPushButton::clicked, this, [this]() { generate(); });
		connect(keyButton_, &QPushButton::clicked, this, [this]() { setApiKey(); });
		connect(&spinner_, &QTimer::timeout, this, [this]() {
			static const QString frames = QStringLiteral("⠋⠙⠹⠸⠼⠴⠦⠧⠇⠏");
			status_->setText(QStringLiteral("%1  Generating variations…").arg(frames.at(spinFrame_++ % frames.size())));
		});
		connect(field, &QObject::destroyed, this, &QDialog::reject);
		refreshKeyState();
	}

private:
	void refreshKeyState()
	{
		const bool hasKey = SecretStore::hasApiKey(SpeechProvider::OpenAI);
		keyButton_->setVisible(!hasKey);
		process_->setEnabled(hasKey);
		status_->setText(hasKey ? QStringLiteral("Process sends the original text to OpenAI.")
					: QStringLiteral("Set an OpenAI API key to generate variations."));
	}

	void setApiKey()
	{
		bool ok = false;
		const QString key = QInputDialog::getText(this, QStringLiteral("OpenAI API key"),
			QStringLiteral("OpenAI API key"), QLineEdit::Password, QString(), &ok).trimmed();
		if (!ok || key.isEmpty())
			return;
		if (SecretStore::saveApiKey(SpeechProvider::OpenAI, key))
			refreshKeyState();
		else
			status_->setText(QStringLiteral("Harpia could not save the OpenAI API key."));
	}

	void generate()
	{
		const QString key = SecretStore::loadApiKey(SpeechProvider::OpenAI);
		if (key.isEmpty()) {
			refreshKeyState();
			return;
		}

		const int count = count_->value();
		QNetworkRequest request(QUrl(QStringLiteral("https://api.openai.com/v1/responses")));
		request.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/json"));
		request.setRawHeader("Authorization", "Bearer " + key.toUtf8());
		request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
		request.setTransferTimeout(180000);
		request.setAttribute(QNetworkRequest::AutoDeleteReplyOnFinishAttribute, true);
		auto *reply = network_.post(request, variationRequest(original_, count, similarLength_->isChecked(),
			singleLine_, model_->currentData().toString(), effort_->currentData().toString()));
		setGenerating(true);
		connect(reply, &QNetworkReply::finished, this, [this, reply, count]() {
			setGenerating(false);
			const auto response = QJsonDocument::fromJson(reply->readAll()).object();
			const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
			if (status == 401 || status == 403) {
				keyButton_->show();
				status_->setText(QStringLiteral("OpenAI denied access. Check the API key and its model permissions."));
				return;
			}
			QString error = response.value("error").toObject().value("message").toString();
			if (reply->error() != QNetworkReply::NoError || status != 200 || !error.isEmpty()) {
				if (error.isEmpty())
					error = reply->error() != QNetworkReply::NoError ? reply->errorString()
						: QStringLiteral("OpenAI returned HTTP %1.").arg(status);
				status_->setText(error);
				return;
			}
			const QStringList variations = readVariations(response, original_, count, error);
			if (!error.isEmpty())
				status_->setText(error);
			else
				showVariations(variations);
		});
	}

	void setGenerating(bool generating)
	{
		QWidget *controls[] = {count_, similarLength_, model_, effort_, keyButton_, process_, results_};
		for (QWidget *control : controls)
			control->setEnabled(!generating);
		if (generating) {
			spinFrame_ = 0;
			status_->setText(QStringLiteral("Generating variations…"));
			spinner_.start(90);
		} else {
			spinner_.stop();
		}
	}

	void showVariations(const QStringList &variations)
	{
		auto *list = new QWidget(results_);
		auto *rows = new QVBoxLayout(list);
		rows->setContentsMargins(0, 0, 0, 0);
		for (int i = 0; i < variations.size(); ++i) {
			auto *row = new QHBoxLayout;
			auto *use = new QPushButton(QStringLiteral("Use"), list);
			use->setAccessibleName(QStringLiteral("Use variation %1").arg(i + 1));
			use->setAutoDefault(false);
			auto *edit = new VariationEdit(variations[i], [use]() { use->click(); }, list);
			edit->setAccessibleName(QStringLiteral("Variation %1").arg(i + 1));
			edit->setFixedHeight(70);
			row->addWidget(edit, 1);
			row->addWidget(use, 0, Qt::AlignTop);
			rows->addLayout(row);
			connect(use, &QPushButton::clicked, this, [this, edit, i]() {
				const QString text = edit->toPlainText();
				if (text.trimmed().isEmpty()) {
					status_->setText(QStringLiteral("Enter text before applying this variation."));
				} else if (!isEditable(field_) || !field_->isVisible()) {
					status_->setText(QStringLiteral("The original field is no longer available."));
				} else if (replaceFieldText(field_, text)) {
					status_->setText(QStringLiteral("Variation %1 applied.").arg(i + 1));
				} else {
					status_->setText(QStringLiteral("The field did not accept this variation."));
				}
			});
		}
		rows->addStretch();
		results_->setWidget(list);
		status_->setText(QStringLiteral("Click a variation to replace the original field."));
	}

	const QPointer<QWidget> field_;
	const QString original_;
	const bool singleLine_;
	QNetworkAccessManager network_;
	QTimer spinner_;
	int spinFrame_ = 0;
	QSlider *count_;
	QCheckBox *similarLength_;
	QComboBox *model_;
	QComboBox *effort_;
	QLabel *status_;
	QScrollArea *results_;
	QPushButton *process_;
	QPushButton *keyButton_;
};

class InspectorTextMenu : public QObject {
public:
	explicit InspectorTextMenu(QWidget *inspector) : QObject(inspector), inspector_(inspector)
	{
		qApp->installEventFilter(this);
	}

protected:
	bool eventFilter(QObject *watched, QEvent *event) override
	{
		if (event->type() != QEvent::ContextMenu)
			return false;
		auto *widget = qobject_cast<QWidget *>(watched);
		if (!widget || !inspector_->isAncestorOf(widget) || widget->window() != inspector_->window())
			return false;

		QWidget *field = widget;
		auto *area = qobject_cast<QAbstractScrollArea *>(widget->parentWidget());
		if (area && area->viewport() == widget)
			field = area;
		if (!isEditable(field) || field->contextMenuPolicy() != Qt::DefaultContextMenu)
			return false;

		auto *context = static_cast<QContextMenuEvent *>(event);
		QPointer<QMenu> menu;
		if (auto *line = qobject_cast<QLineEdit *>(field))
			menu = line->createStandardContextMenu();
		else if (auto *plain = qobject_cast<QPlainTextEdit *>(field))
			menu = plain->createStandardContextMenu(context->pos());
		else if (auto *rich = qobject_cast<QTextEdit *>(field))
			menu = rich->createStandardContextMenu(context->pos());
		if (!menu)
			return false;

		menu->addSeparator();
		auto *create = menu->addAction(QStringLiteral("Create variations"));
		create->setEnabled(!fieldText(field).trimmed().isEmpty());
		QPointer<QWidget> target(field);
		context->accept();
		const bool generate = menu->exec(context->globalPos()) == create;
		delete menu.data();
		if (generate && isEditable(target) && !fieldText(target).trimmed().isEmpty())
			(new TextVariationsDialog(target))->open();
		return true;
	}

private:
	QWidget *inspector_;
};

} // namespace

void installInspectorTextVariations(QWidget *inspector)
{
	new InspectorTextMenu(inspector);
}

} // namespace harpia
