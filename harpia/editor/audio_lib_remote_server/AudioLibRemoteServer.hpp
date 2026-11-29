#pragma once

#include "AudioLibRemoteServerSound.hpp"

#include <QNetworkAccessManager>
#include <QPointer>
#include <QSslCertificate>

#include <functional>
#include <optional>

class QNetworkReply;

namespace harpia {

class AudioLibRemoteServer : public QObject {
	Q_OBJECT
public:
	static constexpr int PageSize = 100;
	struct SearchOptions {
		QString query;
		QString name;
		QString path;
		QString extension;
		std::optional<double> minDuration;
		std::optional<double> maxDuration;
		QString orderBy = QStringLiteral("name");
		bool descending = false;
		bool playableOnly = false;
	};

	struct Page {
		QList<AudioLibRemoteServerSound> sounds;
		int total = 0;
	};

	struct Failure {
		QString message;
		QString report;
	};

	struct PreviewRange {
		QByteArray bytes;
		qint64 size = 0;
		Failure failure;
	};
	using ReadPreviewRange = std::function<PreviewRange(QNetworkAccessManager &, qint64 offset)>;

	static AudioLibRemoteServer &shared();
	static QUrl serverAddress(QString address);
	static QString importsDir();

	const QUrl &address() const { return address_; }
	QUrl activeAddress() const;
	const QList<QSslCertificate> &certificates() const { return certificates_; }
	const QString &certificateName() const { return certificateName_; }
	const QString &password() const { return password_; }
	bool autoDiscover() const { return autoDiscover_; }
	const QString &discoveryStatus() const { return discoveryStatus_; }
	bool setConnection(const QUrl &address, const QList<QSslCertificate> &certificates,
			   const QString &password, const QString &certificateName = {}, bool autoDiscover = true);
	void discover();

	QNetworkReply *search(const SearchOptions &options, int offset);
	Page readPage(QNetworkReply &reply, int offset, Failure &failure) const;

	// Snapshots the selected URL and credentials for a decoder with its own network manager.
	ReadPreviewRange previewSource(const AudioLibRemoteServerSound &sound) const;

	// Streams to a temporary file and publishes the complete file in folder.
	// The reply can be aborted by the caller. The callback runs on completion
	// while context is alive. A null reply reports a startup error in error.
	QNetworkReply *download(const AudioLibRemoteServerSound &sound, const QString &folder, QObject *context,
				std::function<void(const QString &file, const Failure &failure)> finished,
				QString &error);

signals:
	void connectionChanged();
	void discoveryFinished(bool connected);

private:
	struct Credentials {
		QList<QSslCertificate> certificates;
		QString certificateName;
		QString password;
		QByteArray deviceKey;
	};

	explicit AudioLibRemoteServer(QObject *parent);
	bool isSameServer(const QUrl &url) const;
	bool storeConnection(const QUrl &address, const QList<QSslCertificate> &certificates, const QString &password,
			     const QString &certificateName, bool autoDiscover, const QByteArray &deviceKey);
	void probeDevice(const QUrl &address, const QString &hostname, const QByteArray &deviceKey);
	void discoverWifi();
	void finishDiscovery(bool connected, const QString &status);
	QNetworkReply *get(const QUrl &url, const QString &operation);
	static QNetworkReply *get(QNetworkAccessManager &network, const QUrl &url, const QString &operation,
				  const Credentials &credentials, const QByteArray &range = {});

	QUrl address_;
	QList<QSslCertificate> certificates_;
	QString certificateName_;
	QString password_;
	QByteArray deviceKey_;
	bool autoDiscover_ = true;
	bool usingUsb_ = false;
	QString discoveryStatus_;
	QNetworkAccessManager network_;
	QNetworkAccessManager discoveryNetwork_;
	QPointer<QNetworkReply> discoveryReply_;
};

} // namespace harpia
