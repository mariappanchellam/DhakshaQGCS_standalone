/****************************************************************************
 *
 * DhakshaGroundControl: owns the single active gimbal camera.
 *
 ****************************************************************************/

#include "DhakshaCameraManager.h"
#include "DhakshaNativePlayer.h"
#include "SiyiGimbalCamera.h"
#include "SiyiZt6GimbalCamera.h"
#include "SkydroidGimbalCamera.h"

#ifndef DHAKSHA_CAMERA_NO_QGC
#include "DhakshaFlightLog.h"
#include "QGCApplication.h"
#include "QGCToolbox.h"
#include "SettingsManager.h"
#include "VideoManager.h"
#include "VideoSettings.h"
#endif

#include <QQmlEngine>
#include <QSettings>
#include <QFile>
#include <QTimer>

namespace {
    const char* kSettingsGroup  = "DhakshaCamera";
    const char* kConfiguredKey  = "configured";     // set once the operator applied a camera
    const char* kVendorKey      = "vendor";
    const char* kIpKey          = "ip";
    const char* kRtspKey        = "rtspUrl";
    const char* kNightRtspKey   = "nightRtspUrl";
    const char* kVideoModeKey   = "videoMode";
    // Read by GstVideoReceiver when it opens the RTSP stream
    const char* kRtspLatencyKey = "DhakshaCamera/rtspLatencyMs";
    const char* kRtspTcpKey     = "DhakshaCamera/rtspTcp";
    // Day address saved by builds before the Skydroid's real one (port 554 stream=1) was known
    const char* kOldSkydroidRtsp = "rtsp://192.168.144.108:554/stream=0";
    const char* kGimbalSpeedKey = "DhakshaCamera/gimbalMaxSpeed";
    const char* kGimbalControlsKey = "DhakshaCamera/gimbalControlsShown";
    const char* kThermalPaletteKey = "DhakshaCamera/thermalPalette";
    const char* kZt6ThermalPaletteKey = "DhakshaCamera/thermalPaletteZt6";
    const char* kPipCameraKey   = "pipCamera";
    const char* kNativeVideoKey = "nativeVideo";
    const char* kNativeTransportKey = "nativeTransport";
    const char* kNativeMaxFpsKey = "nativeMaxFps";

    QString vendorKey(int vendor)
    {
        return QStringLiteral("vendor%1").arg(vendor);
    }
}

DhakshaCameraManager* DhakshaCameraManager::instance()
{
    static DhakshaCameraManager* manager = new DhakshaCameraManager();
    return manager;
}

QObject* DhakshaCameraManager::qmlSingletonFactory(QQmlEngine*, QJSEngine*)
{
    DhakshaCameraManager* manager = instance();
    QQmlEngine::setObjectOwnership(manager, QQmlEngine::CppOwnership);
    return manager;
}

DhakshaCameraManager::DhakshaCameraManager(QObject* parent)
    : QObject(parent)
{
    QSettings settings;
    settings.beginGroup(kSettingsGroup);
    // The fleet flies the Skydroid camera, so a fresh install (or one whose settings were wiped by
    // reinstalling) starts with it; a vendor the operator applied is used as saved
    _vendor = VendorSkydroid;
    if (settings.value(kConfiguredKey, false).toBool()) {
        // Skydroid, ZR10 and ZT6; a camera type an earlier build saved (ViewPro, ZR10 over MAVLink) becomes Skydroid
        const int saved = settings.value(kVendorKey, VendorSkydroid).toInt();
        _vendor = (saved == VendorZr10 || saved == VendorZt6) ? saved : VendorSkydroid;
    }
    _pipCamera = settings.value(kPipCameraKey, true).toBool();
    _nativeVideo = settings.value(kNativeVideoKey, true).toBool();
    _nativeTransport = qBound(static_cast<int>(NativeTransportTcp), settings.value(kNativeTransportKey, NativeTransportTcp).toInt(),
                              static_cast<int>(NativeTransportUdp));
    _nativeMaxFps = qBound(0, settings.value(kNativeMaxFpsKey, 0).toInt(), 60);
    settings.endGroup();
    _loadVendorSettings();
}

QStringList DhakshaCameraManager::vendorNames() const
{
    return { tr("None"), QStringLiteral("Skydroid"), QStringLiteral("ZR10"), QStringLiteral("ZT6") };
}

QString DhakshaCameraManager::defaultCameraIp(int vendor)
{
    switch (vendor) {
    case VendorSkydroid:    return QStringLiteral("192.168.144.108");
    case VendorZr10:        return QStringLiteral("192.168.144.25");
    case VendorZt6:         return QStringLiteral("192.168.144.25");
    default:                return QString();
    }
}

QString DhakshaCameraManager::defaultRtspUrl(int vendor)
{
    switch (vendor) {
    case VendorSkydroid:    return QStringLiteral("rtsp://192.168.144.108:554/stream=1");
    case VendorZr10:        return QStringLiteral("rtsp://192.168.144.25:8554/main.264");
    // Main stream: the zoom camera, once SiyiZt6GimbalCamera set the stitching mode
    case VendorZt6:         return QStringLiteral("rtsp://192.168.144.25:8554/video1");
    default:                return QString();
    }
}

QString DhakshaCameraManager::defaultNightRtspUrl(int vendor)
{
    switch (vendor) {
    case VendorSkydroid:    return QStringLiteral("rtsp://192.168.144.108:555/stream=2");
    // Sub stream: the thermal camera
    case VendorZt6:         return QStringLiteral("rtsp://192.168.144.25:8554/video2");
    default:                return QString();
    }
}

void DhakshaCameraManager::_loadVendorSettings()
{
    QSettings settings;
    settings.beginGroup(kSettingsGroup);
    settings.beginGroup(vendorKey(_vendor));
    setCameraIp(settings.value(kIpKey, defaultCameraIp(_vendor)).toString());
    QString rtspUrl = settings.value(kRtspKey, defaultRtspUrl(_vendor)).toString();
    if (_vendor == VendorSkydroid && rtspUrl == QLatin1String(kOldSkydroidRtsp)) {
        rtspUrl = defaultRtspUrl(_vendor);
    }
    setRtspUrl(rtspUrl);
    setNightRtspUrl(settings.value(kNightRtspKey, defaultNightRtspUrl(_vendor)).toString());
    setVideoMode(settings.value(kVideoModeKey, defaultVideoMode(_vendor)).toInt());
}

void DhakshaCameraManager::_saveSettings()
{
    QSettings settings;
    settings.beginGroup(kSettingsGroup);
    settings.setValue(kConfiguredKey, true);
    settings.setValue(kVendorKey, _vendor);
    settings.beginGroup(vendorKey(_vendor));
    settings.setValue(kIpKey, _cameraIp);
    settings.setValue(kRtspKey, _rtspUrl);
    settings.setValue(kNightRtspKey, _nightRtspUrl);
    settings.setValue(kVideoModeKey, _videoMode);
}

void DhakshaCameraManager::setVendor(int vendor)
{
    vendor = qBound(0, vendor, VendorCount - 1);
    if (vendor != _vendor) {
        _vendor = vendor;
        emit vendorChanged();
        emit pipAvailableChanged();
        _loadVendorSettings();
    }
}

void DhakshaCameraManager::setCameraIp(const QString& cameraIp)
{
    const QString trimmed = cameraIp.trimmed();
    if (trimmed != _cameraIp) {
        _cameraIp = trimmed;
        emit cameraIpChanged();
    }
}

void DhakshaCameraManager::setRtspUrl(const QString& rtspUrl)
{
    const QString trimmed = rtspUrl.trimmed();
    if (trimmed != _rtspUrl) {
        _rtspUrl = trimmed;
        emit rtspUrlChanged();
        emit pipAvailableChanged();
    }
}

void DhakshaCameraManager::setNightRtspUrl(const QString& rtspUrl)
{
    const QString trimmed = rtspUrl.trimmed();
    if (trimmed != _nightRtspUrl) {
        _nightRtspUrl = trimmed;
        emit nightRtspUrlChanged();
        emit pipAvailableChanged();
    }
}

int DhakshaCameraManager::skydroidGimbalStyle() const
{
    return QSettings().value(SkydroidGimbalCamera::kGimbalStyleKey, SkydroidGimbalCamera::kDefaultGimbalStyle).toInt();
}

void DhakshaCameraManager::setSkydroidGimbalStyle(int style)
{
    if (style != skydroidGimbalStyle()) {
        QSettings().setValue(SkydroidGimbalCamera::kGimbalStyleKey, style);
        emit skydroidGimbalStyleChanged();
    }
}

int DhakshaCameraManager::defaultVideoMode(int vendor)
{
    // The ZR10 over the SIYI link froze with QGC's 17 ms buffer; Skydroid plays well with it. The ZT6 uses
    // the same SIYI link
    return (vendor == VendorZr10 || vendor == VendorZt6) ? VideoSmooth : VideoLowDelay;
}

void DhakshaCameraManager::setVideoMode(int mode)
{
    mode = qBound(static_cast<int>(VideoLowDelay), mode, static_cast<int>(VideoReliable));
    if (mode != _videoMode) {
        _videoMode = mode;
        emit videoModeChanged();
    }
}

int DhakshaCameraManager::gimbalMaxSpeed() const
{
    return qBound(kMinGimbalSpeed, QSettings().value(kGimbalSpeedKey, kMaxGimbalSpeed).toInt(), kMaxGimbalSpeed);
}

void DhakshaCameraManager::setGimbalMaxSpeed(int degreesPerSecond)
{
    degreesPerSecond = qBound(kMinGimbalSpeed, degreesPerSecond, kMaxGimbalSpeed);
    if (degreesPerSecond != gimbalMaxSpeed()) {
        QSettings().setValue(kGimbalSpeedKey, degreesPerSecond);
        emit gimbalMaxSpeedChanged();
    }
}

bool DhakshaCameraManager::gimbalControlsShown() const
{
    return QSettings().value(kGimbalControlsKey, true).toBool();
}

void DhakshaCameraManager::setGimbalControlsShown(bool shown)
{
    if (shown != gimbalControlsShown()) {
        QSettings().setValue(kGimbalControlsKey, shown);
        emit gimbalControlsShownChanged();
    }
}

QStringList DhakshaCameraManager::thermalPaletteNames() const
{
    if (_vendor == VendorZt6) {
        return SiyiZt6GimbalCamera::paletteNames();
    }
    // In the order of the camera's palette numbers (Topotek IMG command 00..07)
    return { tr("White hot"), tr("Black hot"), tr("Ironbow"), tr("Rainbow"),
             tr("Glowbow"), tr("Autumn"), tr("Winter"), tr("Hot metal") };
}

QString DhakshaCameraManager::_thermalPaletteKey() const
{
    return QLatin1String(_vendor == VendorZt6 ? kZt6ThermalPaletteKey : kThermalPaletteKey);
}

int DhakshaCameraManager::thermalPalette() const
{
    const int palette = QSettings().value(_thermalPaletteKey(), 0).toInt();
    return (palette >= 0 && palette < thermalPaletteNames().size()) ? palette : 0;
}

void DhakshaCameraManager::setThermalPalette(int palette)
{
    if (palette < 0 || palette >= thermalPaletteNames().size()) {
        return;
    }
    QSettings().setValue(_thermalPaletteKey(), palette);
    emit thermalPaletteChanged();
    // Sent even when unchanged, so choosing it again fixes a camera that was changed elsewhere
    if (_camera) {
        _camera->setThermalPalette(palette);
    }
}

void DhakshaCameraManager::restoreVendorDefaults()
{
    setCameraIp(defaultCameraIp(_vendor));
    setRtspUrl(defaultRtspUrl(_vendor));
    setNightRtspUrl(defaultNightRtspUrl(_vendor));
}

void DhakshaCameraManager::toggleNightView()
{
    if (_vendor == VendorNone || (!_nightView && _nightRtspUrl.isEmpty())) {
        return;
    }
    _nightView = !_nightView;
    emit nightViewChanged();
    _showVideo(_nightView ? _nightRtspUrl : _rtspUrl);
    _updatePipVideo();
}

bool DhakshaCameraManager::pipAvailable() const
{
    return _vendor != VendorNone && !_nightRtspUrl.isEmpty() && !_rtspUrl.isEmpty();
}

void DhakshaCameraManager::setPipCamera(bool camera)
{
    if (camera != _pipCamera) {
        _pipCamera = camera;
        QSettings settings;
        settings.beginGroup(kSettingsGroup);
        settings.setValue(kPipCameraKey, camera);
        emit pipCameraChanged();
        _updatePipVideo();
    }
}

void DhakshaCameraManager::_updatePipVideo()
{
    // The box shows whichever camera is not on the main screen; with the map in the box the second
    // stream stops, so the radio and the MK15 only carry it while it is shown
    const QString url = _pipCamera && pipAvailable() ? (_nightView ? _rtspUrl : _nightRtspUrl) : QString();
#ifndef DHAKSHA_CAMERA_NO_QGC
    VideoManager* videoManager = qgcApp()->toolbox()->videoManager();
    if (videoManager) {
        videoManager->setSecondaryRtspUrl(url);
    }
#else
    Q_UNUSED(url)
#endif
}

void DhakshaCameraManager::apply()
{
    _saveSettings();
    start();
}

void DhakshaCameraManager::start()
{
    _createCamera();
    _applyVideoMode();
    _applyNativeVideo();
    _startVideoStream();
    _updatePipVideo();
    emit videoRestartRequested();

#ifndef DHAKSHA_CAMERA_NO_QGC
    // The app's memory goes into the flight log every 30 s: when Android closes the app for using too much,
    // no crash report is written, and the rising numbers are the only trace
    QTimer* memoryTimer = new QTimer(this);
    memoryTimer->setInterval(30000);
    connect(memoryTimer, &QTimer::timeout, this, []() {
        QFile statm(QStringLiteral("/proc/self/statm"));
        if (statm.open(QIODevice::ReadOnly)) {
            const QList<QByteArray> fields = statm.readAll().split(' ');
            if (fields.size() > 1) {
                DhakshaFlightLog::write(QStringLiteral("Memory: %1 MB in use").arg(fields.at(1).toLongLong() * 4096 / (1024 * 1024)));
            }
        }
    });
    memoryTimer->start();
#endif
}

QString DhakshaCameraManager::lastRunReport()
{
#ifndef DHAKSHA_CAMERA_NO_QGC
    return DhakshaFlightLog::previousRunReport();
#else
    return QString();
#endif
}

QString DhakshaCameraManager::flightLogPath()
{
#ifndef DHAKSHA_CAMERA_NO_QGC
    return DhakshaFlightLog::filePath();
#else
    return QString();
#endif
}

bool DhakshaCameraManager::nativeVideoSupported()
{
    return DhakshaNativePlayer::supported();
}

void DhakshaCameraManager::setNativeVideo(bool native)
{
    if (native != _nativeVideo) {
        _nativeVideo = native;
        QSettings settings;
        settings.beginGroup(kSettingsGroup);
        settings.setValue(kNativeVideoKey, native);
        _applyNativeVideo();
    }
}

void DhakshaCameraManager::setNativeMaxFps(int maxFps)
{
    maxFps = qBound(0, maxFps, 60);
    if (maxFps != _nativeMaxFps) {
        _nativeMaxFps = maxFps;
        QSettings settings;
        settings.beginGroup(kSettingsGroup);
        settings.setValue(kNativeMaxFpsKey, maxFps);
        emit nativeMaxFpsChanged();
    }
}

void DhakshaCameraManager::setNativeTransport(int transport)
{
    transport = qBound(static_cast<int>(NativeTransportTcp), transport, static_cast<int>(NativeTransportUdp));
    if (transport != _nativeTransport) {
        _nativeTransport = transport;
        QSettings settings;
        settings.beginGroup(kSettingsGroup);
        settings.setValue(kNativeTransportKey, transport);
        emit nativeTransportChanged();
    }
}

void DhakshaCameraManager::setNativeVideoStatus(const QString& status)
{
    if (status != _nativeVideoStatus) {
        _nativeVideoStatus = status;
        emit nativeVideoStatusChanged();
    }
}

void DhakshaCameraManager::_applyNativeVideo()
{
    _nativeVideoActive = nativeVideoSupported() && _nativeVideo && (_vendor != VendorNone);
#ifndef DHAKSHA_CAMERA_NO_QGC
    qgcApp()->toolbox()->videoManager()->setMainVideoExternal(_nativeVideoActive);
#endif
    emit nativeVideoChanged();
}

void DhakshaCameraManager::_createCamera()
{
    if (_camera) {
        _camera->deleteLater();
        _camera = nullptr;
    }

    switch (_vendor) {
    case VendorSkydroid:
        _camera = new SkydroidGimbalCamera(_cameraIp, _rtspUrl, this);
        break;
    case VendorZr10:
        _camera = new SiyiGimbalCamera(_cameraIp, _rtspUrl, this);
        break;
    case VendorZt6:
        _camera = new SiyiZt6GimbalCamera(_cameraIp, _rtspUrl, this);
        break;
    default:
        break;
    }
    if (_camera && _camera->thermalPaletteSupported()) {
        // The saved night palette, each time the camera (re)connects, e.g. after it was powered off
        connect(_camera, &DhakshaGimbalCamera::connectedChanged, this, [this, camera = _camera]() {
            if (camera == _camera && camera->connected()) {
                camera->setThermalPalette(thermalPalette());
            }
        });
    }
    emit cameraChanged();
}

void DhakshaCameraManager::_startVideoStream()
{
    if (_nightView) {
        _nightView = false;
        emit nightViewChanged();
    }
    if (_vendor != VendorNone) {
        _showVideo(_rtspUrl);
    }
}

void DhakshaCameraManager::_showVideo(const QString& rtspUrl)
{
    if (!rtspUrl.isEmpty() && (rtspUrl != _mainVideoUrl)) {
        _mainVideoUrl = rtspUrl;
        emit mainVideoUrlChanged();
    }
#ifndef DHAKSHA_CAMERA_NO_QGC
    if (rtspUrl.isEmpty()) {
        return;
    }
    VideoSettings* videoSettings = qgcApp()->toolbox()->settingsManager()->videoSettings();
    videoSettings->rtspUrl()->setRawValue(rtspUrl);
    videoSettings->videoSource()->setRawValue(VideoSettings::videoSourceRTSP);
#else
    Q_UNUSED(rtspUrl)
#endif
}

void DhakshaCameraManager::_applyVideoMode()
{
    const int  latencyMs = _videoMode == VideoSmooth ? 150 : _videoMode == VideoReliable ? 100 : 17;
    const bool tcp       = _videoMode == VideoReliable;

    QSettings settings;
    const bool changed = settings.value(kRtspLatencyKey, 17).toInt() != latencyMs || settings.value(kRtspTcpKey, false).toBool() != tcp;
    settings.setValue(kRtspLatencyKey, latencyMs);
    settings.setValue(kRtspTcpKey, tcp);
#ifndef DHAKSHA_CAMERA_NO_QGC
    // The receiver reads these when it opens the stream, so a running stream is reopened
    VideoManager* videoManager = qgcApp()->toolbox()->videoManager();
    if (changed && videoManager) {
        videoManager->stopVideo();
        videoManager->startVideo();
    }
#else
    Q_UNUSED(changed)
#endif
}
