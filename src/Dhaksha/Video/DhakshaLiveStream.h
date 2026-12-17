/****************************************************************************
 *
 * DhakshaGroundControl: "Go Live" - streams the main camera to the Dhaksha video
 * server from inside the app (replaces the DhakshaKey / Termux streaming app).
 *
 * The operator sets the server, the drone's stream name, the password and the
 * quality once (General settings > Live Stream); the Go Live button on the Fly
 * View then starts and stops the stream. While live is wanted a failed or dropped
 * stream is retried every few seconds. The frames come from whichever player shows
 * the main camera (see GstLiveStreamer), or from a built-in test picture.
 *
 * Upload address, as DhakshaKey used: rtmp://SERVER:1935/live/NAME?user=drone&pass=PASSWORD
 *
 ****************************************************************************/

#pragma once

#include <QObject>
#include <QStringList>
#include <QTimer>

class QQmlEngine;
class QJSEngine;

class DhakshaLiveStream : public QObject
{
    Q_OBJECT

public:
    Q_PROPERTY(bool         available       READ available                              CONSTANT)   ///< Built with GStreamer
    Q_PROPERTY(QString      serverIp        READ serverIp       WRITE setServerIp       NOTIFY settingsChanged)
    Q_PROPERTY(QString      streamName      READ streamName     WRITE setStreamName     NOTIFY settingsChanged)
    Q_PROPERTY(QString      password        READ password       WRITE setPassword       NOTIFY settingsChanged)
    Q_PROPERTY(QString      customUrl       READ customUrl      WRITE setCustomUrl      NOTIFY settingsChanged)  ///< Full rtmp:// address; overrides server, name and password
    Q_PROPERTY(int          quality         READ quality        WRITE setQuality        NOTIFY settingsChanged)
    Q_PROPERTY(QStringList  qualityNames    READ qualityNames                           CONSTANT)
    Q_PROPERTY(bool         testVideo       READ testVideo      WRITE setTestVideo      NOTIFY settingsChanged)  ///< Stream a test picture instead of the camera
    Q_PROPERTY(QString      displayUrl      READ displayUrl                             NOTIFY settingsChanged)  ///< Upload address with the password hidden
    Q_PROPERTY(QString      watchUrl        READ watchUrl                               NOTIFY settingsChanged)  ///< Where viewers watch (HLS on port 8888)
    Q_PROPERTY(bool         wanted          READ wanted                                 NOTIFY statusChanged)    ///< Go Live pressed (stays on while retrying)
    Q_PROPERTY(bool         live            READ live                                   NOTIFY statusChanged)    ///< Video reaches the server
    Q_PROPERTY(QString      status          READ status                                 NOTIFY statusChanged)    ///< Short text for the Fly View

    static DhakshaLiveStream* instance();
    static QObject* qmlSingletonFactory(QQmlEngine*, QJSEngine*);

    static bool available();
    QString     serverIp    () const { return _serverIp; }
    QString     streamName  () const { return _streamName; }
    QString     password    () const { return _password; }
    QString     customUrl   () const { return _customUrl; }
    int         quality     () const { return _quality; }
    bool        testVideo   () const { return _testVideo; }
    QStringList qualityNames() const;
    QString     displayUrl  () const;
    QString     watchUrl    () const;
    bool        wanted      () const { return _wanted; }
    bool        live        () const;
    QString     status      () const { return _status; }

    void setServerIp    (const QString& serverIp);
    void setStreamName  (const QString& streamName);
    void setPassword    (const QString& password);
    void setCustomUrl   (const QString& customUrl);
    void setQuality     (int quality);
    void setTestVideo   (bool testVideo);

    Q_INVOKABLE void start  ();
    Q_INVOKABLE void stop   ();
    Q_INVOKABLE void toggle () { _wanted ? stop() : start(); }

    /// The upload address with the password, or empty when the settings are incomplete
    QString uploadUrl() const;

    static constexpr int kDefaultQuality = 4;       ///< 360p, DhakshaKey's default
    static constexpr int kRetryMs = 5000;

signals:
    void settingsChanged();
    void statusChanged();

private:
    explicit DhakshaLiveStream(QObject* parent = nullptr);

    void _save          ();
    void _startEngine   ();
    void _restartIfLive ();
    void _onEngineState ();
    void _updateStatus  ();

    QString _serverIp;
    QString _streamName;
    QString _password;
    QString _customUrl;
    int     _quality    = kDefaultQuality;
    bool    _testVideo  = false;
    bool    _wanted     = false;
    QString _status;
    QString _lastError;
    QTimer  _retryTimer;
    QTimer  _statusTimer;
};
