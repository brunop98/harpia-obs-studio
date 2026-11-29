#include "AudioLibRemoteServer.hpp"

#ifdef Q_OS_WIN
#include "AudioLibRemoteServerWindowsTrust.hpp"
#endif

#include "../MediaFiles.hpp"
#include "../subtitles/SecretStore.hpp"
#include "../../Version.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QEventLoop>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>
#include <QMetaEnum>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QSet>
#include <QSettings>
#include <QSslConfiguration>
#include <QSslError>
#include <QSslKey>
#include <QSslSocket>
#include <QStandardPaths>
#include <QTemporaryFile>
#include <QThread>
#include <QTimer>

#include <algorithm>
#include <limits>
#include <memory>
#include <utility>

namespace harpia {
namespace {

// Keep the settings key used by existing XA1 profiles.
constexpr auto kConnectionKey = "xa1/connection";
constexpr auto kTlsError = "xa1TlsError";
constexpr auto kTlsIssues = "xa1TlsIssues";
constexpr auto kRequestDetails = "xa1RequestDetails";
const QUrl kUsbAddress(QStringLiteral("http://127.0.0.1:8766"));

bool isUsbOrigin(const QUrl &url)
{
	return url.scheme() == kUsbAddress.scheme() && url.host() == kUsbAddress.host() && url.port() == kUsbAddress.port();
}

QSettings connectionSettings()
{
	return QSettings(QSettings::defaultFormat(), QSettings::UserScope,
			 QStringLiteral("Harpia"), QStringLiteral("Recorder"));
}

bool isDeviceHostname(const QString &name)
{
	static const QRegularExpression pattern(QStringLiteral(R"(\Axa1-[0-9a-f]{16}\.local\z)"));
	return pattern.match(name).hasMatch();
}

QString deviceHostname(const QByteArray &key)
{
	if (key.size() != 32)
		return {};
	return QStringLiteral("xa1-%1.local").arg(QString::fromLatin1(key.first(8).toHex()));
}

QByteArray xa1DeviceKey(const QSslCertificate &certificate)
{
	const QByteArray publicKey = certificate.publicKey().toDer();
	if (publicKey.isEmpty())
		return {};
	const QByteArray key = QCryptographicHash::hash(publicKey, QCryptographicHash::Sha256);
	const auto names = certificate.subjectAlternativeNames().values(QSsl::DnsEntry);
	return names.contains(deviceHostname(key), Qt::CaseInsensitive) ? key : QByteArray{};
}

QByteArray selectedDeviceKey(const QList<QSslCertificate> &certificates)
{
	return certificates.size() == 1 ? xa1DeviceKey(certificates.first()) : QByteArray{};
}

bool missingIssuer(const QSslError &error)
{
	switch (error.error()) {
	case QSslError::UnableToGetIssuerCertificate:
	case QSslError::UnableToGetLocalIssuerCertificate:
	case QSslError::UnableToVerifyFirstCertificate:
	case QSslError::SelfSignedCertificate:
	case QSslError::SelfSignedCertificateInChain:
	case QSslError::CertificateUntrusted:
		return true;
	default:
		return false;
	}
}

struct DiscoveryEndpoint {
	QUrl address;
	QString hostname;
};

QList<DiscoveryEndpoint> discoveryEndpoints(const QJsonArray &rows, const QString &wanted)
{
	QList<DiscoveryEndpoint> endpoints;
	for (const auto &value : rows) {
		const auto row = value.toObject();
		const auto hostname = row.value(QStringLiteral("hostname")).toString();
		const QHostAddress ip(row.value(QStringLiteral("address")).toString());
		const int port = row.value(QStringLiteral("panelPort")).toInt();
		if (!isDeviceHostname(hostname) || (!wanted.isEmpty() && hostname != wanted) ||
		    ip.protocol() != QAbstractSocket::IPv4Protocol || ip.isLoopback() || ip.isMulticast() ||
		    ip == QHostAddress::AnyIPv4 || ip == QHostAddress::Broadcast || port <= 0 || port > 65535)
			continue;
		QUrl address;
		address.setScheme(QStringLiteral("https"));
		address.setHost(ip.toString());
		address.setPort(port);
		endpoints.append({address, hostname});
	}
	return endpoints;
}

QString certificateError(const QList<QSslError> &errors)
{
	const auto has = [&errors](QSslError::SslError reason) {
		return std::any_of(errors.cbegin(), errors.cend(),
				   [reason](const QSslError &error) { return error.error() == reason; });
	};
	if (has(QSslError::HostNameMismatch))
		return QStringLiteral("The XA1 certificate does not match this address. Copy the HTTPS address shown in Servidor XA1.");
	if (has(QSslError::CertificateExpired) || has(QSslError::CertificateNotYetValid))
		return QStringLiteral("The XA1 certificate is outside its validity dates. Check the clocks on the XA1 and this PC.");
	return QStringLiteral("Could not verify XA1 HTTPS. Choose its device certificate or current LAN CA in Connection….");
}

template<typename Enum>
QString enumName(Enum value)
{
	const char *key = QMetaEnum::fromType<Enum>().valueToKey(int(value));
	return key ? QString::fromLatin1(key) : QStringLiteral("Unknown");
}

QString certificateFingerprint(const QSslCertificate &certificate)
{
	return QString::fromLatin1(certificate.digest(QCryptographicHash::Sha256).toHex(':').toUpper());
}

QStringList certificateDetails(const QString &label, const QSslCertificate &certificate)
{
	QStringList lines{label};
	const auto commonName = [](const QStringList &values) {
		const QString name = values.join(QStringLiteral(", ")).simplified();
		return name.isEmpty() ? QStringLiteral("(no common name)") : name;
	};
	lines << QStringLiteral("  Subject CN: %1").arg(commonName(certificate.subjectInfo(QSslCertificate::CommonName)))
	      << QStringLiteral("  Issuer CN: %1").arg(commonName(certificate.issuerInfo(QSslCertificate::CommonName)))
	      << QStringLiteral("  SHA-256: %1").arg(certificateFingerprint(certificate))
	      << QStringLiteral("  Validity: %1 to %2")
			     .arg(certificate.effectiveDate().toUTC().toString(Qt::ISODate),
				  certificate.expiryDate().toUTC().toString(Qt::ISODate));
	const auto alternatives = certificate.subjectAlternativeNames();
	QStringList names = alternatives.values(QSsl::DnsEntry);
#if QT_VERSION >= QT_VERSION_CHECK(6, 11, 0)
	names.append(alternatives.values(QSsl::IpAddressEntry));
#endif
	if (!names.isEmpty())
		lines << QStringLiteral("  DNS/IP names: %1").arg(names.join(QStringLiteral(", ")).simplified());
	return lines;
}

QString serverOrigin(const QUrl &url)
{
	return url.adjusted(QUrl::RemoveUserInfo | QUrl::RemovePath | QUrl::RemoveQuery | QUrl::RemoveFragment)
		.toString(QUrl::FullyEncoded);
}

QString transportError(const QNetworkReply &reply)
{
	// HTTP errors can embed the request target in errorString(). Only use
	// socket/TLS messages so searches and media paths stay out of the report.
	switch (reply.error()) {
	case QNetworkReply::ConnectionRefusedError:
	case QNetworkReply::RemoteHostClosedError:
	case QNetworkReply::HostNotFoundError:
	case QNetworkReply::TimeoutError:
	case QNetworkReply::OperationCanceledError:
	case QNetworkReply::SslHandshakeFailedError:
	case QNetworkReply::TemporaryNetworkFailureError:
	case QNetworkReply::NetworkSessionFailedError: {
		QString detail = reply.errorString();
		const QUrl url = reply.url();
		const QString origin = serverOrigin(url);
		detail.replace(url.toString(QUrl::FullyEncoded), origin);
		detail.replace(url.toString(), origin);
		return detail.simplified();
	}
	default:
		return enumName(reply.error());
	}
}

QString requestError(const QNetworkReply &reply, int expectedStatus = 200)
{
	const QString tlsError = reply.property(kTlsError).toString();
	if (!tlsError.isEmpty())
		return tlsError;
	const int status = reply.attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
	if (reply.error() == QNetworkReply::NoError && status == expectedStatus)
		return {};
	if (status == 401)
		return QStringLiteral("Enter the XA1 password in Connection…");
	if (status == 404)
		return QStringLiteral("The XA1 could not find this item. Check the address or refresh the catalog.");
	if (status == 503 && reply.rawHeader("X-XA1-Offline") == QByteArrayLiteral("1"))
		return QStringLiteral("Waiting for the XA1 over USB…");
	if (status == 503)
		return QStringLiteral("The XA1 catalog is getting ready. Try Refresh in a moment.");
	if (reply.error() == QNetworkReply::SslHandshakeFailedError)
		return QStringLiteral("XA1 HTTPS failed. %1").arg(transportError(reply));
	if (status == expectedStatus)
		return QStringLiteral("The XA1 transfer did not complete. %1").arg(transportError(reply));
	if (status != 0)
		return QStringLiteral("The XA1 replied with HTTP %1.").arg(status);
	return QStringLiteral("Could not reach the XA1. %1").arg(transportError(reply));
}

AudioLibRemoteServer::Failure describeFailure(const QNetworkReply &reply, const QString &message)
{
	QStringList lines{
		QStringLiteral("XA1 request failed"),
		QStringLiteral("Time (UTC): %1").arg(QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs)),
		QStringLiteral("Harpia: %1").arg(QString::fromLatin1(appVersion())),
		QStringLiteral("Message: %1").arg(message),
	};
	lines.append(reply.property(kRequestDetails).toStringList());
	const int status = reply.attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
	lines << QStringLiteral("HTTP status: %1").arg(status > 0 ? QString::number(status)
								 : QStringLiteral("No response"))
	      << QStringLiteral("Qt network error: %1 (%2)").arg(enumName(reply.error())).arg(int(reply.error()));
	const QString detail = transportError(reply);
	if (detail != enumName(reply.error()) && !message.contains(detail))
		lines << QStringLiteral("Transport error: %1").arg(detail);
	const auto ssl = reply.sslConfiguration();
	if (ssl.sessionProtocol() != QSsl::UnknownProtocol)
		lines << QStringLiteral("TLS protocol: %1").arg(enumName(ssl.sessionProtocol()));
	if (ssl.peerCertificate().isNull())
		lines << QStringLiteral("Peer certificate: unavailable");
	else
		lines.append(certificateDetails(QStringLiteral("Peer certificate:"), ssl.peerCertificate()));
	const QStringList issues = reply.property(kTlsIssues).toStringList();
	if (!issues.isEmpty()) {
		lines << QStringLiteral("TLS verification errors:");
		lines.append(issues);
	}
	return {message, lines.join(QLatin1Char('\n'))};
}

QString localFileName(const QString &name)
{
	const QFileInfo file(name);
	QString base = file.completeBaseName().left(100);
	static const QRegularExpression invalid(QStringLiteral("[<>:\"/\\\\|?*\\x00-\\x1f]"));
	static const QRegularExpression reserved(
		QStringLiteral("^(CON|PRN|AUX|NUL|COM[1-9¹²³]|LPT[1-9¹²³])($|\\.)"),
		QRegularExpression::CaseInsensitiveOption);
	base.replace(invalid, QStringLiteral("_"));
	base = base.trimmed();
	if (base.isEmpty() || reserved.match(base).hasMatch())
		base.prepend(QStringLiteral("XA1 "));
	return base + QLatin1Char('.') + file.suffix().toLower();
}

} // namespace

AudioLibRemoteServer &AudioLibRemoteServer::shared()
{
	static auto *catalog = new AudioLibRemoteServer(QCoreApplication::instance());
	return *catalog;
}

AudioLibRemoteServer::AudioLibRemoteServer(QObject *parent) : QObject(parent)
{
	QSettings settings = connectionSettings();
	const QVariantMap saved = settings.value(QLatin1String(kConnectionKey)).toMap();
	if (saved.isEmpty()) {
		// Older builds stored the address and certificate as separate values.
		address_ = serverAddress(settings.value(QStringLiteral("xa1/address")).toString());
		certificates_ = QSslCertificate::fromData(settings.value(QStringLiteral("xa1/caCertificates")).toByteArray());
		certificateName_ = settings.value(QStringLiteral("xa1/caCertificateName")).toString();
	} else {
		address_ = serverAddress(saved.value(QStringLiteral("address")).toString());
		certificates_ = QSslCertificate::fromData(saved.value(QStringLiteral("caCertificates")).toByteArray());
		certificateName_ = saved.value(QStringLiteral("certificateName")).toString();
		autoDiscover_ = saved.value(QStringLiteral("autoDiscover"), true).toBool();
		deviceKey_ = saved.value(QStringLiteral("deviceKey")).toByteArray();
		if (deviceKey_.size() != 32)
			deviceKey_.clear();
		const QByteArray sealed = saved.value(QStringLiteral("sealedPassword")).toByteArray();
		password_ = QString::fromUtf8(SecretStore::unsealForUser(sealed));
	}
	network_.setProxy(QNetworkProxy(QNetworkProxy::NoProxy));
	network_.setAutoDeleteReplies(true);
	discoveryNetwork_.setProxy(QNetworkProxy(QNetworkProxy::NoProxy));
	discoveryNetwork_.setAutoDeleteReplies(true);
}

QUrl AudioLibRemoteServer::serverAddress(QString address)
{
	address = address.trimmed();
	if (address.isEmpty())
		return {};
	if (!address.contains(QLatin1String("://")))
		address.prepend(QStringLiteral("https://"));
	QUrl url(address, QUrl::StrictMode);
	if (!url.isValid() || (url.scheme() != QLatin1String("https") && !isUsbOrigin(url)) || url.host().isEmpty() ||
	    !url.userInfo().isEmpty() || url.hasQuery() || url.hasFragment() ||
	    (!url.path().isEmpty() && url.path() != QLatin1String("/")) || url.port() == 0)
		return {};
	url.setPort(url.port(8443));
	url.setPath(QString());
	return url;
}

QUrl AudioLibRemoteServer::activeAddress() const
{
	return usingUsb_ ? kUsbAddress : address_;
}

bool AudioLibRemoteServer::setConnection(const QUrl &address, const QList<QSslCertificate> &certificates,
			       const QString &password, const QString &certificateName, bool autoDiscover)
{
	const QPointer<QNetworkReply> pending = discoveryReply_;
	discoveryReply_.clear();
	if (pending)
		pending->abort();

	const QByteArray key = address == address_ && certificates == certificates_ ? deviceKey_ : QByteArray{};
	discoveryStatus_.clear();
	return storeConnection(address, certificates, password, certificateName, autoDiscover, key);
}

bool AudioLibRemoteServer::storeConnection(const QUrl &address, const QList<QSslCertificate> &certificates,
					  const QString &password, const QString &certificateName,
					  bool autoDiscover, const QByteArray &deviceKey)
{
	QVariantMap saved;
	saved.insert(QStringLiteral("address"), address.toString());
	saved.insert(QStringLiteral("certificateName"), certificateName);
	saved.insert(QStringLiteral("autoDiscover"), autoDiscover);
	saved.insert(QStringLiteral("deviceKey"), deviceKey);
	QByteArray pem;
	for (const QSslCertificate &certificate : certificates)
		pem += certificate.toPem();
	saved.insert(QStringLiteral("caCertificates"), pem);
#ifdef Q_OS_WIN
	if (!password.isEmpty()) {
		const QByteArray sealed = SecretStore::sealForUser(password.toUtf8());
		if (sealed.isEmpty())
			return false;
		saved.insert(QStringLiteral("sealedPassword"), sealed);
	}
#endif
	// Save the credential and its server together so a partial update cannot
	// associate the saved password with a different endpoint.
	QSettings settings = connectionSettings();
	settings.setValue(QLatin1String(kConnectionKey), saved);
	settings.sync();
	if (settings.status() != QSettings::NoError)
		return false;

	address_ = address;
	certificates_ = certificates;
	certificateName_ = certificateName;
	password_ = password;
	autoDiscover_ = autoDiscover;
	if (!autoDiscover_)
		usingUsb_ = false;
	deviceKey_ = deviceKey;
	network_.clearAccessCache();
	emit connectionChanged();
	return true;
}

void AudioLibRemoteServer::discover()
{
	if (!autoDiscover_ || discoveryReply_)
		return;
	QUrl probe = kUsbAddress;
	probe.setPath(QStringLiteral("/-/connection"));
	QNetworkRequest request(probe);
	request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
	request.setTransferTimeout(3500);
	auto *reply = discoveryNetwork_.head(request);
	discoveryReply_ = reply;
	connect(reply, &QNetworkReply::finished, this, [this, reply]() {
		if (discoveryReply_ != reply)
			return;
		discoveryReply_.clear();
		const bool available = reply->error() == QNetworkReply::NoError &&
			reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 204 &&
			reply->rawHeader("X-XA1-Transport") == QByteArrayLiteral("usb");
		if (std::exchange(usingUsb_, available) != available)
			emit connectionChanged();
		if (available)
			finishDiscovery(true, QStringLiteral("Connected to XA1 over USB."));
		else
			discoverWifi();
	});
}

void AudioLibRemoteServer::discoverWifi()
{
	QNetworkRequest request(QUrl(QStringLiteral("http://127.0.0.1:3000/api/xa1")));
	request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
	request.setAttribute(QNetworkRequest::CacheLoadControlAttribute, QNetworkRequest::AlwaysNetwork);
	request.setAttribute(QNetworkRequest::CookieLoadControlAttribute, QNetworkRequest::Manual);
	request.setAttribute(QNetworkRequest::CookieSaveControlAttribute, QNetworkRequest::Manual);
	request.setTransferTimeout(7000);
	auto *reply = discoveryNetwork_.get(request);
	discoveryReply_ = reply;
	constexpr qint64 maxDiscoveryBytes = 16 * 1024;
	reply->setReadBufferSize(maxDiscoveryBytes + 1);
	connect(reply, &QIODevice::readyRead, reply, [reply] {
		if (reply->bytesAvailable() > maxDiscoveryBytes)
			reply->abort();
	});
	connect(reply, &QNetworkReply::finished, this, [this, reply] {
		if (discoveryReply_ != reply)
			return;
		discoveryReply_.clear();
		if (reply->error() != QNetworkReply::NoError ||
		    reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() != 200) {
			finishDiscovery(false, QStringLiteral("Connect the XA1 by USB or start ADB Master for Wi-Fi discovery."));
			return;
		}
		const auto data = QJsonDocument::fromJson(reply->readAll()).object().value(QStringLiteral("data"));
		if (!data.isArray()) {
			finishDiscovery(false, QStringLiteral("ADB Master returned an invalid XA1 discovery response."));
			return;
		}

		const QByteArray key = deviceKey_.isEmpty() ? selectedDeviceKey(certificates_) : deviceKey_;
		QString wanted = deviceHostname(key);
		if (wanted.isEmpty() && isDeviceHostname(address_.host()))
			wanted = address_.host();
		const auto candidates = discoveryEndpoints(data.toArray(), wanted);
		if (candidates.isEmpty()) {
			finishDiscovery(false, QStringLiteral("Looking for the XA1 over USB or Wi-Fi…"));
			return;
		}
		const auto previous = std::find_if(candidates.cbegin(), candidates.cend(), [this](const auto &endpoint) {
			return endpoint.address == address_;
		});
		if (previous != candidates.cend()) {
			probeDevice(previous->address, previous->hostname, key);
			return;
		}
		QSet<QString> devices;
		for (const auto &endpoint : candidates)
			devices.insert(endpoint.hostname);
		if (devices.size() > 1) {
			finishDiscovery(false, QStringLiteral("More than one XA1 found. Enter your phone’s address in Connection…."));
			return;
		}
		const auto &candidate = candidates.first();
		if (wanted.isEmpty() && !address_.isEmpty() && !password_.isEmpty()) {
			// A legacy password is tied to its original address until we can pair that device.
			finishDiscovery(false, QStringLiteral("XA1 found at %1. Enter that address and its password in Connection….")
						       .arg(candidate.address.toString()));
			return;
		}
		probeDevice(candidate.address, candidate.hostname, key);
	});
}

void AudioLibRemoteServer::probeDevice(const QUrl &address, const QString &hostname, const QByteArray &deviceKey)
{
	QUrl target = address;
	target.setPath(QStringLiteral("/-/connection"));
	// Discovery never carries credentials. Each subsequent catalog or media request checks the device key.
	auto *reply = get(network_, target, QStringLiteral("XA1 discovery"), {certificates_, certificateName_, {}, deviceKey});
	discoveryReply_ = reply;
	QTimer::singleShot(5000, reply, [reply] {
		if (!reply->isFinished())
			reply->abort();
	});
	connect(reply, &QNetworkReply::finished, this, [this, reply, address, hostname, deviceKey] {
		if (discoveryReply_ != reply)
			return;
		discoveryReply_.clear();
		const QByteArray key = xa1DeviceKey(reply->sslConfiguration().peerCertificate());
		if (reply->error() != QNetworkReply::NoError || reply->property(kTlsError).isValid() ||
		    reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() != 204 ||
		    reply->rawHeader("X-XA1-Host") != hostname.toLatin1() || deviceHostname(key) != hostname ||
		    (!deviceKey.isEmpty() && deviceKey != key)) {
			finishDiscovery(false, QStringLiteral("XA1 found. Check its device certificate or current LAN CA in Connection…."));
			return;
		}
		if ((address != address_ || key != deviceKey_) &&
		    !storeConnection(address, certificates_, password_, certificateName_, true, key)) {
			finishDiscovery(false, QStringLiteral("Could not save the discovered XA1 connection."));
			return;
		}
		finishDiscovery(true, QStringLiteral("Connected to XA1 at %1.").arg(address.host()));
	});
}

void AudioLibRemoteServer::finishDiscovery(bool connected, const QString &status)
{
	discoveryStatus_ = status;
	emit discoveryFinished(connected);
}

bool AudioLibRemoteServer::isSameServer(const QUrl &url) const
{
	const QUrl server = activeAddress();
	return !server.isEmpty() && url.isValid() && url.scheme() == server.scheme() &&
	       url.host() == server.host() && url.port(443) == server.port() &&
	       url.userInfo().isEmpty() && !url.hasFragment();
}

QNetworkReply *AudioLibRemoteServer::get(const QUrl &url, const QString &operation)
{
	return get(network_, url, operation, {certificates_, certificateName_, password_, deviceKey_});
}

QNetworkReply *AudioLibRemoteServer::get(QNetworkAccessManager &network, const QUrl &url, const QString &operation,
					const Credentials &credentials, const QByteArray &range)
{
	const bool usb = isUsbOrigin(url);
	const QByteArray configuredKey = usb ? QByteArray{} : selectedDeviceKey(credentials.certificates);
	const QByteArray pin = usb ? QByteArray{} : (credentials.deviceKey.isEmpty() ? configuredKey : credentials.deviceKey);
	QNetworkRequest request(url);
	request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
	request.setTransferTimeout(15000);
	request.setRawHeader("Accept-Encoding", "identity");
	if (!range.isEmpty())
		request.setRawHeader("Range", range);
	if (!credentials.password.isEmpty())
		request.setRawHeader("Authorization", "Basic " + (QByteArray("xa1:") + credentials.password.toUtf8()).toBase64());
	if (!usb && configuredKey.isEmpty() && !credentials.certificates.isEmpty()) {
		QSslConfiguration ssl = request.sslConfiguration();
		ssl.addCaCertificates(credentials.certificates);
		request.setSslConfiguration(ssl);
	}
	bool verifyIp = false;
#ifdef Q_OS_WIN
	verifyIp = !usb && configuredKey.isEmpty() && !credentials.certificates.isEmpty() &&
		   QSslSocket::activeBackend() == QLatin1String("schannel") && !QHostAddress(url.host()).isNull();
#endif
	QNetworkAccessManager *manager = &network;
	if (verifyIp || !pin.isEmpty()) {
		// Qt may reuse TLS decisions on a pooled connection. Check each request before sending HTTP.
		manager = new QNetworkAccessManager(&network);
		manager->setProxy(network.proxy());
		manager->setAutoDeleteReplies(true);
	}
	auto *reply = manager->get(request);
	if (manager != &network) {
		connect(reply, &QNetworkReply::finished, manager, &QObject::deleteLater);
		connect(reply, &QNetworkReply::encrypted, reply, [reply, pin, verifyIp, authorities = credentials.certificates] {
			if (reply->property(kTlsError).isValid()) {
				reply->abort();
				return;
			}
			if (!pin.isEmpty() && xa1DeviceKey(reply->sslConfiguration().peerCertificate()) != pin) {
				reply->setProperty(kTlsError, QStringLiteral("The XA1 device key has changed. Check its certificate in Connection…."));
				reply->abort();
				return;
			}
#ifdef Q_OS_WIN
			if (verifyIp && !verifyAudioLibRemoteServerCertificate(reply->url(), reply->sslConfiguration(), authorities)) {
				reply->setProperty(kTlsError, QStringLiteral("Could not verify the XA1 certificate for the saved CA and IP address."));
				reply->setProperty(kTlsIssues, QStringList{QStringLiteral("  Windows did not verify the peer against the saved XA1 CA and IP.")});
				reply->abort();
			}
#else
			Q_UNUSED(verifyIp);
			Q_UNUSED(authorities);
#endif
		});
	}
	// Snapshot only shareable connection settings. A reply can finish after
	// the user has edited the connection that produced it.
	QStringList details{
		QStringLiteral("Operation: %1").arg(operation),
		QStringLiteral("Server: %1").arg(serverOrigin(url)),
		QStringLiteral("Password configured: %1")
			.arg(credentials.password.isEmpty() ? QStringLiteral("No") : QStringLiteral("Yes")),
		QStringLiteral("TLS backend: %1").arg(QSslSocket::activeBackend()),
	};
	if (credentials.certificates.isEmpty()) {
		details << QStringLiteral("Configured trust: system certificates");
	} else {
		details << QStringLiteral("Selected certificate file: %1")
			   .arg(credentials.certificateName.isEmpty()
					? QStringLiteral("(name unavailable)")
					: QFileInfo(credentials.certificateName).fileName().simplified());
		for (const QSslCertificate &certificate : credentials.certificates)
			details.append(certificateDetails(QStringLiteral("Configured certificate:"), certificate));
	}
	reply->setProperty(kRequestDetails, details);
	connect(reply, &QNetworkReply::sslErrors, reply,
		[reply, pin, configuredKey, verifyIp, authorities = credentials.certificates](const QList<QSslError> &errors) {
		if (errors.isEmpty())
			return;
		// A selected device certificate can be renewed with the same key at a new IP.
		// Qt still checks the IP, validity dates and all other certificate errors.
		if (!configuredKey.isEmpty() && configuredKey == pin &&
		    xa1DeviceKey(reply->sslConfiguration().peerCertificate()) == pin &&
		    std::all_of(errors.cbegin(), errors.cend(), missingIssuer)) {
			reply->ignoreSslErrors(errors);
			return;
		}
#ifdef Q_OS_WIN
		if (verifyIp &&
		    verifyAudioLibRemoteServerCertificate(reply->url(), reply->sslConfiguration(), authorities, errors)) {
			reply->ignoreSslErrors(errors);
			return;
		}
#else
		Q_UNUSED(authorities);
#endif
		if (verifyIp || !pin.isEmpty())
			reply->ignoreSslErrors(QList<QSslError>{});
		reply->setProperty(kTlsError, certificateError(errors));
		QStringList issues;
		for (const QSslError &error : errors) {
			QString issue = QStringLiteral("  %1 (%2): %3")
						.arg(enumName(error.error())).arg(int(error.error()))
						.arg(error.errorString().simplified());
			if (!error.certificate().isNull())
				issue += QStringLiteral(" [certificate SHA-256: %1]").arg(certificateFingerprint(error.certificate()));
			issues << issue;
		}
		reply->setProperty(kTlsIssues, issues);
	});
	return reply;
}

QNetworkReply *AudioLibRemoteServer::search(const SearchOptions &options, int offset)
{
	const bool favorites = options.orderBy == QLatin1String("favorites");
	QUrl url = activeAddress();
	url.setPath(favorites ? QStringLiteral("/api/v1/audio/library") : QStringLiteral("/api/v1/files/search"));
	QStringList parameters;
	const auto add = [&parameters](const QString &key, const QString &value) {
		// Encode literal '+' as well as spaces for the Go query parser.
		if (!value.isEmpty())
			parameters << key + QLatin1Char('=') + QString::fromLatin1(QUrl::toPercentEncoding(value));
	};
	if (favorites) {
		add(QStringLiteral("sort"), QStringLiteral("favorites"));
		add(QStringLiteral("name"), (options.query + QLatin1Char(' ') + options.name).trimmed());
	} else {
		add(QStringLiteral("q"), options.query);
		add(QStringLiteral("name"), options.name);
		add(QStringLiteral("path"), options.path);
		add(QStringLiteral("ext"), options.extension);
		if (options.playableOnly)
			add(QStringLiteral("playable"), QStringLiteral("1"));
		add(QStringLiteral("orderBy"), options.orderBy);
		add(QStringLiteral("order"), options.descending ? QStringLiteral("desc") : QStringLiteral("asc"));
	}
	if (options.minDuration)
		add(QStringLiteral("minDuration"), QString::number(*options.minDuration, 'g', QLocale::FloatingPointShortest));
	if (options.maxDuration)
		add(QStringLiteral("maxDuration"), QString::number(*options.maxDuration, 'g', QLocale::FloatingPointShortest));
	add(QStringLiteral("limit"), QString::number(PageSize));
	add(QStringLiteral("offset"), QString::number(offset));
	url.setQuery(parameters.join(QLatin1Char('&')), QUrl::StrictMode);
	return get(url, QStringLiteral("Catalog search"));
}

AudioLibRemoteServer::Page AudioLibRemoteServer::readPage(QNetworkReply &reply, int offset, Failure &failure) const
{
	failure = {};
	const QString error = requestError(reply);
	if (!error.isEmpty()) {
		failure = describeFailure(reply, error);
		return {};
	}
	const QJsonObject body = QJsonDocument::fromJson(reply.readAll()).object();
	const QJsonValue items = body.value(QStringLiteral("items"));
	const QJsonArray rows = items.toArray();
	const bool favorites = reply.url().path() == QLatin1String("/api/v1/audio/library");
	const QJsonValue nextOffset = body.value(QStringLiteral("nextOffset"));
	const int total = body.value(QStringLiteral("total")).toInt(-1);
	if (!items.isArray() || rows.size() > PageSize ||
	    (favorites ? !nextOffset.isNull() && (rows.size() != PageSize || nextOffset.toInt(-1) != offset + PageSize) : total < 0)) {
		failure = describeFailure(reply, QStringLiteral("The XA1 returned an invalid catalog response."));
		return {};
	}
	Page page;
	page.total = favorites ? (nextOffset.isNull() ? offset + int(rows.size()) : -1) : total;
	// The server's web-player filter omits audio formats that Harpia can decode.
	// Keep the server's pagination and filter for the editor's formats here.
	for (const QJsonValue &item : rows) {
		const QJsonObject row = item.toObject();
		AudioLibRemoteServerSound sound;
		sound.name = row.value(QStringLiteral("name")).toString();
		sound.path = row.value(QStringLiteral("path")).toString();
		const QString downloadUrl = row.value(QStringLiteral("downloadUrl")).toString();
		if (downloadUrl.isEmpty())
			continue;
		sound.downloadUrl = reply.url().resolved(QUrl(downloadUrl));
		if (sound.name.startsWith(QLatin1String("._")) || sound.path.contains(QLatin1String("__MACOSX/")) ||
		    !isAudioFile(sound.name) || !isSameServer(sound.downloadUrl) || sound.path.isEmpty())
			continue;
		const QString listenUrl = row.value(QStringLiteral("listenUrl")).toString();
		if (!listenUrl.isEmpty()) {
			const QUrl listen = reply.url().resolved(QUrl(listenUrl));
			if (isSameServer(listen))
				sound.listenUrl = listen;
		}
		sound.sizeBytes = row.value(QStringLiteral("sizeBytes")).toInteger(-1);
		sound.durationSeconds = row.value(QStringLiteral("durationSeconds")).toDouble(-1);
		sound.durationExact = row.value(QStringLiteral("durationExact")).toBool();
		page.sounds.append(std::move(sound));
	}
	return page;
}

AudioLibRemoteServer::ReadPreviewRange AudioLibRemoteServer::previewSource(const AudioLibRemoteServerSound &sound) const
{
	// Harpia can decode some formats for which XA1 publishes only a download URL.
	// The file endpoint supports byte ranges for both modes.
	const QUrl url = sound.listenUrl.isEmpty() ? sound.downloadUrl : sound.listenUrl;
	if (!isSameServer(url))
		return {};

	return [url, credentials = Credentials{certificates_, certificateName_, password_, deviceKey_}](
		       QNetworkAccessManager &network, qint64 offset) -> PreviewRange {
		if (offset < 0)
			return {{}, 0, {QStringLiteral("Invalid XA1 audio offset."), {}}};
		constexpr qint64 rangeSize = 256 * 1024;
		const qint64 last = offset + std::min(rangeSize - 1, std::numeric_limits<qint64>::max() - offset);
		const qint64 capacity = last - offset + 1;
		const QByteArray range = "bytes=" + QByteArray::number(offset) + "-" + QByteArray::number(last);
		auto *reply = get(network, url, QStringLiteral("Stream preview"), credentials, range);
		reply->setReadBufferSize(capacity + 1);

		QEventLoop wait;
		QTimer cancel;
		bool oversized = false;
		const auto status = [reply] { return reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(); };
		connect(reply, &QNetworkReply::metaDataChanged, &wait, [reply, status] {
			if (status() == 200)
				reply->abort(); // server ignored Range
		});
		connect(reply, &QIODevice::readyRead, &wait, [&] {
			if (reply->bytesAvailable() > capacity) {
				oversized = true;
				reply->abort();
			}
		});
		connect(&cancel, &QTimer::timeout, &wait, [reply] {
			if (QThread::currentThread()->isInterruptionRequested())
				reply->abort();
		});
		PreviewRange result;
		const auto finish = [&] {
			QString error = requestError(*reply, 206);
			if (status() == 200)
				error = QStringLiteral("The XA1 did not accept the requested audio byte range.");
			else if (oversized)
				error = QStringLiteral("The XA1 sent more audio data than requested.");
			if (error.isEmpty()) {
				static const QRegularExpression rangePattern(QStringLiteral(R"(^bytes ([0-9]+)-([0-9]+)/([0-9]+)$)"));
				const auto match = rangePattern.match(QString::fromLatin1(reply->rawHeader("Content-Range")));
				bool firstOk = false, lastOk = false, sizeOk = false;
				const qint64 first = match.captured(1).toLongLong(&firstOk);
				const qint64 end = match.captured(2).toLongLong(&lastOk);
				const qint64 size = match.captured(3).toLongLong(&sizeOk);
				const QByteArray encoding = reply->rawHeader("Content-Encoding");
				if (!firstOk || !lastOk || !sizeOk || first != offset || end < first || size <= end ||
				    end != std::min(last, size - 1) || reply->bytesAvailable() != end - first + 1 ||
				    (!encoding.isEmpty() && encoding.toLower() != "identity")) {
					error = QStringLiteral("The XA1 returned an invalid audio byte range.");
				} else {
					result.bytes = reply->readAll();
					result.size = size;
				}
			}
			if (!error.isEmpty())
				result.failure = describeFailure(*reply, error);
			wait.quit();
		};
		connect(reply, &QNetworkReply::finished, &wait, finish);
		cancel.start(25);
		if (reply->isFinished())
			finish();
		else
			wait.exec();
		return result;
	};
}

QString AudioLibRemoteServer::importsDir()
{
	return QDir(QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation))
		.filePath(QStringLiteral("XA1 Audio"));
}

QNetworkReply *AudioLibRemoteServer::download(const AudioLibRemoteServerSound &sound, const QString &folder,
					     QObject *context,
					     std::function<void(const QString &, const Failure &)> finished,
					     QString &error)
{
	error.clear();
	if (!isSameServer(sound.downloadUrl) || !isAudioFile(sound.name)) {
		error = QStringLiteral("This sound is from a different connection. Refresh the XA1 catalog.");
		return nullptr;
	}
	const QDir dir(folder);
	auto file = std::make_shared<QTemporaryFile>(dir.filePath(QStringLiteral(".download-XXXXXX")));
	if (!QDir().mkpath(folder) || !file->open()) {
		error = QStringLiteral("Could not open a local file for the XA1 download.");
		return nullptr;
	}
	auto *reply = get(sound.downloadUrl, QStringLiteral("Sound download"));
	reply->setReadBufferSize(256 * 1024);
	auto hash = std::make_shared<QCryptographicHash>(QCryptographicHash::Sha256);
	const auto writeAvailable = [reply, file, hash]() {
		const QByteArray data = reply->readAll();
		if (reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() != 200)
			return true;
		if (file->write(data) != data.size())
			return false;
		hash->addData(data);
		return true;
	};
	connect(reply, &QNetworkReply::readyRead, reply, [writeAvailable, reply]() {
		if (!writeAvailable())
			reply->abort();
	});
	connect(reply, &QNetworkReply::finished, context,
		[reply, file, hash, writeAvailable, sound, dir, finished = std::move(finished)]() {
			QString failure = requestError(*reply);
			if (file->error() != QFileDevice::NoError ||
			    (failure.isEmpty() && (!writeAvailable() || !file->flush())))
				failure = QStringLiteral("Could not save the XA1 download to this PC.");
			if (failure.isEmpty() && (file->size() <= 0 ||
			    (sound.sizeBytes >= 0 && file->size() != sound.sizeBytes)))
				failure = QStringLiteral("The XA1 file changed or arrived incomplete. Refresh and try again.");
			if (!failure.isEmpty()) {
				finished({}, describeFailure(*reply, failure));
				return;
			}
			// A new version of a sound gets its own path. Existing projects
			// keep their original bytes, and repeat imports reuse the copy.
			const QString digest = QString::fromLatin1(hash->result().toHex());
			const QString destination = dir.filePath(digest + QLatin1Char('/') + localFileName(sound.name));
			if (dir.mkpath(digest) && file->rename(destination)) {
				file->setAutoRemove(false);
			} else {
				QFile existing(destination);
				QCryptographicHash verify(QCryptographicHash::Sha256);
				if (!existing.open(QIODevice::ReadOnly) || !verify.addData(&existing) ||
				    verify.result() != hash->result()) {
					finished({}, describeFailure(*reply, QStringLiteral("Could not finalize the local copy of this XA1 sound.")));
					return;
				}
			}
			finished(destination, {});
		});
	return reply;
}

} // namespace harpia
