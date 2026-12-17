/****************************************************************************
 *
 * DhakshaGroundControl: "Go Live" from inside the app. See DhakshaLiveStream.h.
 *
 ****************************************************************************/

#include "DhakshaLiveStream.h"

#include "DhakshaCameraManager.h"
#include "DhakshaFlightLog.h"

#ifdef QGC_GST_STREAMING
#include "GstLiveStreamer.h"
#endif

#include <QQmlEngine>
#include <QRegularExpression>
#include <QSettings>
#include <QUrl>

namespace {

const char* kSettingsGroup  = "DhakshaLive";
const char* kServerKey      = "serverIp";
const char* kNameKey        = "streamName";
const char* kPasswordKey    = "password";
const char* kCustomUrlKey   = "customUrl";
const char* kQualityKey     = "quality";
const char* kTestVideoKey   = "testVideo";

const char* kDefaultServer  = "15.252.170.151";
const char* kDefaultName    = "drone1";
constexpr int kRtmpPort     = 1935;
constexpr int kHlsPort      = 8888;

struct Quality {
    const char* name;
    const char* shortName;
    int width;
    int height;
    int fps;
    int kbps;
};

// DhakshaKey's field-tested sizes and rates (240p..720p), plus 1080p, 144p and the camera's own video
const Quality kQualities[] = {
    { QT_TRANSLATE_NOOP("DhakshaLiveStream", "Same as camera (no re-encoding)"), "camera",    0,    0,  0,    0 },
    { QT_TRANSLATE_NOOP("DhakshaLiveStream", "1080p - 25 fps - 2.5 Mbps"),       "1080p",  1920, 1080, 25, 2500 },
    { QT_TRANSLATE_NOOP("DhakshaLiveStream", "720p - 20 fps - 800 kbps"),        "720p",   1280,  720, 20,  800 },
    { QT_TRANSLATE_NOOP("DhakshaLiveStream", "480p - 15 fps - 300 kbps"),        "480p",    848,  480, 15,  300 },
    { QT_TRANSLATE_NOOP("DhakshaLiveStream", "360p - 15 fps - 150 kbps"),        "360p",    640,  360, 15,  150 },
    { QT_TRANSLATE_NOOP("DhakshaLiveStream", "240p - 10 fps - 100 kbps"),        "240p",    432,  240, 10,  100 },
    { QT_TRANSLATE_NOOP("DhakshaLiveStream", "144p - 5 fps - 40 kbps (very slow internet)"), "144p", 256, 144, 5, 40 },
};
constexpr int kQualityCount = static_cast<int>(sizeof(kQualities) / sizeof(kQualities[0]));

QString hostWithPort(const QString& server, int defaultPort)
{
    const QString trimmed = server.trimmed();
    return trimmed.contains(QLatin1Char(':')) ? trimmed : QStringLiteral("%1:%2").arg(trimmed).arg(defaultPort);
}

QString formatSeconds(qint64 seconds)
{
    return QStringLiteral("%1:%2").arg(seconds / 60, 2, 10, QLatin1Char('0')).arg(seconds % 60, 2, 10, QLatin1Char('0'));
}

}  // namespace

DhakshaLiveStream* DhakshaLiveStream::instance()
{
    static DhakshaLiveStream* stream = new DhakshaLiveStream();
    return stream;
}

QObject* DhakshaLiveStream::qmlSingletonFactory(QQmlEngine*, QJSEngine*)
{
    DhakshaLiveStream* stream = instance();
    QQmlEngine::setObjectOwnership(stream, QQmlEngine::CppOwnership);
    return stream;
}

DhakshaLiveStream::DhakshaLiveStream(QObject* parent)
    : QObject(parent)
{
    QSettings settings;
    settings.beginGroup(kSettingsGroup);
    _serverIp   = settings.value(kServerKey, QLatin1String(kDefaultServer)).toString();
    _streamName = settings.value(kNameKey, QLatin1String(kDefaultName)).toString();
    _password   = settings.value(kPasswordKey).toString();
    _customUrl  = settings.value(kCustomUrlKey).toString();
    _quality    = qBound(0, settings.value(kQualityKey, kDefaultQuality).toInt(), kQualityCount - 1);
    _testVideo  = settings.value(kTestVideoKey, false).toBool();
    settings.endGroup();

    _retryTimer.setSingleShot(true);
    _retryTimer.setInterval(kRetryMs);
    connect(&_retryTimer, &QTimer::timeout, this, [this]() {
        if (_wanted) {
            _startEngine();
        }
    });

    // Live time and rate on the Fly View
    _statusTimer.setInterval(1000);
    connect(&_statusTimer, &QTimer::timeout, this, &DhakshaLiveStream::_updateStatus);

#ifdef QGC_GST_STREAMING
    connect(GstLiveStreamer::instance(), &GstLiveStreamer::stateChanged, this, &DhakshaLiveStream::_onEngineState);
#endif

    // The frames come from the player that shows the main camera: follow it when it changes
    DhakshaCameraManager* cameras = DhakshaCameraManager::instance();
    connect(cameras, &DhakshaCameraManager::nativeVideoChanged, this, &DhakshaLiveStream::_restartIfLive);
    connect(cameras, &DhakshaCameraManager::mainVideoUrlChanged, this, &DhakshaLiveStream::_restartIfLive);
}

bool DhakshaLiveStream::available()
{
#ifdef QGC_GST_STREAMING
    return true;
#else
    return false;
#endif
}

QStringList DhakshaLiveStream::qualityNames() const
{
    QStringList names;
    for (const Quality& quality : kQualities) {
        names << tr(quality.name);
    }
    return names;
}

QString DhakshaLiveStream::uploadUrl() const
{
    if (!_customUrl.trimmed().isEmpty()) {
        return _customUrl.trimmed();
    }
    static const QRegularExpression validName(QStringLiteral("^[A-Za-z0-9._-]+$"));
    if (_serverIp.trimmed().isEmpty() || !validName.match(_streamName.trimmed()).hasMatch()) {
        return QString();
    }
    QString url = QStringLiteral("rtmp://%1/live/%2").arg(hostWithPort(_serverIp, kRtmpPort), _streamName.trimmed());
    if (!_password.isEmpty()) {
        url += QStringLiteral("?user=drone&pass=%1").arg(QString::fromUtf8(QUrl::toPercentEncoding(_password)));
    }
    return url;
}

QString DhakshaLiveStream::displayUrl() const
{
    QString url = uploadUrl();
    const int pass = url.indexOf(QLatin1String("pass="));
    if (pass >= 0) {
        const int end = url.indexOf(QLatin1Char('&'), pass);
        url.replace(pass + 5, (end < 0 ? url.length() : end) - pass - 5, QLatin1String("****"));
    }
    return url;
}

QString DhakshaLiveStream::watchUrl() const
{
    if (!_customUrl.trimmed().isEmpty() || _serverIp.trimmed().isEmpty()) {
        return QString();
    }
    QString host = _serverIp.trimmed().section(QLatin1Char(':'), 0, 0);
    return QStringLiteral("http://%1:%2/live/%3/").arg(host).arg(kHlsPort).arg(_streamName.trimmed());
}

bool DhakshaLiveStream::live() const
{
#ifdef QGC_GST_STREAMING
    return _wanted && GstLiveStreamer::instance()->state() == GstLiveStreamer::StateLive;
#else
    return false;
#endif
}

void DhakshaLiveStream::setServerIp(const QString& serverIp)
{
    if (serverIp.trimmed() != _serverIp) {
        _serverIp = serverIp.trimmed();
        _save();
        _restartIfLive();
    }
}

void DhakshaLiveStream::setStreamName(const QString& streamName)
{
    if (streamName.trimmed() != _streamName) {
        _streamName = streamName.trimmed();
        _save();
        _restartIfLive();
    }
}

void DhakshaLiveStream::setPassword(const QString& password)
{
    if (password != _password) {
        _password = password;
        _save();
        _restartIfLive();
    }
}

void DhakshaLiveStream::setCustomUrl(const QString& customUrl)
{
    if (customUrl.trimmed() != _customUrl) {
        _customUrl = customUrl.trimmed();
        _save();
        _restartIfLive();
    }
}

void DhakshaLiveStream::setQuality(int quality)
{
    quality = qBound(0, quality, kQualityCount - 1);
    if (quality != _quality) {
        _quality = quality;
        _save();
        _restartIfLive();
    }
}

void DhakshaLiveStream::setTestVideo(bool testVideo)
{
    if (testVideo != _testVideo) {
        _testVideo = testVideo;
        _save();
        _restartIfLive();
    }
}

void DhakshaLiveStream::_save()
{
    QSettings settings;
    settings.beginGroup(kSettingsGroup);
    settings.setValue(kServerKey, _serverIp);
    settings.setValue(kNameKey, _streamName);
    settings.setValue(kPasswordKey, _password);
    settings.setValue(kCustomUrlKey, _customUrl);
    settings.setValue(kQualityKey, _quality);
    settings.setValue(kTestVideoKey, _testVideo);
    settings.endGroup();
    emit settingsChanged();
}

void DhakshaLiveStream::start()
{
    if (!available()) {
        _status = tr("Live streaming is not in this build");
        emit statusChanged();
        return;
    }
    if (uploadUrl().isEmpty()) {
        _status = tr("Set the server and stream name under Settings > General > Live Stream");
        emit statusChanged();
        return;
    }
    _wanted = true;
    _lastError.clear();
    DhakshaFlightLog::write(QStringLiteral("Live stream: Go Live pressed (%1)").arg(displayUrl()));
    _startEngine();
    _statusTimer.start();
}

void DhakshaLiveStream::stop()
{
    _wanted = false;
    _retryTimer.stop();
    _statusTimer.stop();
    _lastError.clear();
#ifdef QGC_GST_STREAMING
    GstLiveStreamer::instance()->stop();
#endif
    _updateStatus();
}

void DhakshaLiveStream::_restartIfLive()
{
    if (_wanted) {
        _retryTimer.stop();
        _startEngine();
    }
}

void DhakshaLiveStream::_startEngine()
{
#ifdef QGC_GST_STREAMING
    const QString url = uploadUrl();
    if (url.isEmpty()) {
        stop();
        return;
    }
    const Quality& quality = kQualities[_quality];
    GstLiveStreamer::Config config;
    config.url    = url;
    config.width  = quality.width;
    config.height = quality.height;
    config.fps    = quality.fps;
    config.kbps   = quality.kbps;
    if (_testVideo) {
        config.input = GstLiveStreamer::InputTestPattern;
    } else if (DhakshaCameraManager::instance()->nativeVideoActive()) {
        config.input = GstLiveStreamer::InputFastPlayer;
    } else {
        config.input = GstLiveStreamer::InputStandardPlayer;
    }
    GstLiveStreamer::instance()->start(config);
#endif
    _updateStatus();
}

void DhakshaLiveStream::_onEngineState()
{
#ifdef QGC_GST_STREAMING
    GstLiveStreamer* engine = GstLiveStreamer::instance();
    if (_wanted && engine->state() == GstLiveStreamer::StateError) {
        _lastError = engine->message();
        _retryTimer.start();
    } else if (engine->state() == GstLiveStreamer::StateLive) {
        _lastError.clear();
    }
#endif
    _updateStatus();
}

void DhakshaLiveStream::_updateStatus()
{
    QString status;
#ifdef QGC_GST_STREAMING
    if (_wanted) {
        GstLiveStreamer* engine = GstLiveStreamer::instance();
        const Quality& quality = kQualities[_quality];
        const QString source = _testVideo ? tr(" (test picture)") : QString();
        switch (engine->state()) {
        case GstLiveStreamer::StateLive:
            status = tr("LIVE %1%2  %3  %4 kbps").arg(QLatin1String(quality.shortName), source,
                                                     formatSeconds(engine->liveSeconds())).arg(engine->kbps());
            break;
        case GstLiveStreamer::StateConnecting:
            status = tr("Connecting to the server...");
            break;
        case GstLiveStreamer::StateWaitingForVideo:
            status = tr("Waiting for camera video...");
            break;
        case GstLiveStreamer::StateError:
        case GstLiveStreamer::StateIdle:
            status = _lastError.isEmpty() ? tr("Starting...") : tr("%1 Retrying...").arg(_lastError);
            break;
        }
    }
#endif
    if (status != _status) {
        _status = status;
    }
    emit statusChanged();
}
