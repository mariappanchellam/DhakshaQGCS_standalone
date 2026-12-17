/****************************************************************************
 *
 * DhakshaGroundControl: sends the camera video to a streaming server (RTMP).
 * See GstLiveStreamer.h.
 *
 ****************************************************************************/

#include "GstLiveStreamer.h"

#include "DhakshaFlightLog.h"
#include "QGCLoggingCategory.h"

#include <QMetaObject>
#include <QMutexLocker>

QGC_LOGGING_CATEGORY(LiveStreamLog, "LiveStreamLog")

namespace {

QString quoted(const QString& value)
{
    QString escaped = value;
    escaped.replace(QLatin1Char('\\'), QLatin1String("\\\\"));
    escaped.replace(QLatin1Char('"'), QLatin1String("\\\""));
    return QLatin1Char('"') + escaped + QLatin1Char('"');
}

/// The URL with any pass= value hidden, for logs and messages
QString hidePassword(QString url)
{
    const int pass = url.indexOf(QLatin1String("pass="));
    if (pass >= 0) {
        int end = url.indexOf(QLatin1Char('&'), pass);
        if (end < 0) {
            end = url.length();
        }
        url.replace(pass + 5, end - pass - 5, QLatin1String("****"));
    }
    return url;
}

/// Name of the device's hardware H.264 encoder (Android MediaCodec), or empty
QString hardwareH264Encoder()
{
#if defined(__android__) || defined(Q_OS_ANDROID)
    QString name;
    GList* encoders = gst_element_factory_list_get_elements(GST_ELEMENT_FACTORY_TYPE_VIDEO_ENCODER, GST_RANK_NONE);
    GstCaps* h264 = gst_caps_from_string("video/x-h264");
    GList* h264Encoders = gst_element_factory_list_filter(encoders, h264, GST_PAD_SRC, FALSE);
    for (GList* item = h264Encoders; item != nullptr && name.isEmpty(); item = item->next) {
        const char* factory = GST_OBJECT_NAME(item->data);
        if (g_str_has_prefix(factory, "amcvidenc")) {
            name = QString::fromUtf8(factory);
        }
    }
    gst_plugin_feature_list_free(h264Encoders);
    gst_plugin_feature_list_free(encoders);
    gst_caps_unref(h264);
    return name;
#else
    return QString();
#endif
}

bool elementAvailable(const char* name)
{
    GstElementFactory* factory = gst_element_factory_find(name);
    if (factory == nullptr) {
        return false;
    }
    gst_object_unref(factory);
    return true;
}

}  // namespace

GstLiveStreamer* GstLiveStreamer::instance()
{
    static GstLiveStreamer* streamer = new GstLiveStreamer();
    return streamer;
}

GstLiveStreamer::GstLiveStreamer(QObject* parent)
    : QObject(parent)
{
    _tickTimer.setInterval(kTickMs);
    connect(&_tickTimer, &QTimer::timeout, this, &GstLiveStreamer::_tick);
}

GstLiveStreamer::~GstLiveStreamer()
{
    stop();
}

qint64 GstLiveStreamer::liveSeconds() const
{
    return (_state == StateLive && _sinceLive.isValid()) ? _sinceLive.elapsed() / 1000 : 0;
}

void GstLiveStreamer::start(const Config& config)
{
    stop();

    _config = config;
    _framesIn = 0;
    _bytesOut = 0;
    _buffersOut = 0;
    _lastBytesOut = 0;
    _lastBuffersOut = 0;
    _kbps = 0;
    _sinceStart.start();
    _sinceLastOutput.start();
    _tickTimer.start();

    DhakshaFlightLog::write(QStringLiteral("Live stream: start to %1, input %2, %3x%4 %5 fps %6 kbps")
                                .arg(hidePassword(config.url)).arg(config.input)
                                .arg(config.width).arg(config.height).arg(config.fps).arg(config.kbps));

    if (config.input == InputTestPattern) {
        _input = InputTestPattern;
        _buildPipeline();
    } else {
        // The pipeline is built at the first key frame, once the camera's codec is known
        _setState(StateWaitingForVideo, tr("Waiting for camera video..."));
        _input = config.input;
    }
}

void GstLiveStreamer::stop()
{
    _input = InputNone;
    _tickTimer.stop();
    _teardown();
    {
        QMutexLocker locker(&_feedLock);
        if (_sourceCaps != nullptr) {
            gst_caps_unref(_sourceCaps);
            _sourceCaps = nullptr;
        }
    }
    if (_state != StateIdle) {
        DhakshaFlightLog::write(QStringLiteral("Live stream: stopped"));
    }
    _setState(StateIdle);
}

void GstLiveStreamer::pushAccessUnit(const QByteArray& accessUnit, bool keyFrame, bool h265)
{
    GstLiveStreamer* self = instance();
    if (self->_input.load(std::memory_order_acquire) != InputFastPlayer || accessUnit.isEmpty()) {
        return;
    }

    static GstCaps* h264Caps = gst_caps_from_string("video/x-h264,stream-format=byte-stream,alignment=au");
    static GstCaps* h265Caps = gst_caps_from_string("video/x-h265,stream-format=byte-stream,alignment=au");

    GstBuffer* buffer = gst_buffer_new_allocate(nullptr, static_cast<gsize>(accessUnit.size()), nullptr);
    if (buffer == nullptr) {
        return;
    }
    gst_buffer_fill(buffer, 0, accessUnit.constData(), static_cast<gsize>(accessUnit.size()));
    self->_feed(buffer, keyFrame ? gst_caps_ref(h265 ? h265Caps : h264Caps) : nullptr, keyFrame);
}

void GstLiveStreamer::pushTeeBuffer(GstPad* pad, GstBuffer* buffer)
{
    GstLiveStreamer* self = instance();
    if (self->_input.load(std::memory_order_acquire) != InputStandardPlayer || buffer == nullptr) {
        return;
    }

    const bool keyFrame = !GST_BUFFER_FLAG_IS_SET(buffer, GST_BUFFER_FLAG_DELTA_UNIT);
    self->_feed(gst_buffer_ref(buffer), keyFrame ? gst_pad_get_current_caps(pad) : nullptr, keyFrame);
}

/// Takes ownership of buffer and caps (caps may be null).
void GstLiveStreamer::_feed(GstBuffer* buffer, GstCaps* caps, bool keyFrame)
{
    QMutexLocker locker(&_feedLock);

    if (keyFrame && caps != nullptr) {
        if (_sourceCaps == nullptr || !gst_caps_is_equal(_sourceCaps, caps)) {
            gst_caps_replace(&_sourceCaps, caps);
            if (_appsrc != nullptr) {
                g_object_set(_appsrc, "caps", _sourceCaps, nullptr);
            }
        }
    }
    if (caps != nullptr) {
        gst_caps_unref(caps);
    }

    if (_pipeline == nullptr) {
        if (keyFrame && _sourceCaps != nullptr && !_buildQueued) {
            _buildQueued = true;
            QMetaObject::invokeMethod(this, "_buildPipeline", Qt::QueuedConnection);
        }
        gst_buffer_unref(buffer);
        return;
    }

    if (_appsrc == nullptr || (_needKeyFrame && !keyFrame)) {
        gst_buffer_unref(buffer);
        return;
    }

    // A slow encoder or a stalled upload must not pile up memory: drop until the next key frame
    guint64 queued = 0;
    g_object_get(_appsrc, "current-level-bytes", &queued, nullptr);
    if (queued > kMaxQueuedBytes) {
        _needKeyFrame = true;
        gst_buffer_unref(buffer);
        return;
    }
    _needKeyFrame = false;

    const gint64 nowUs = g_get_monotonic_time();
    if (_baseTimeUs < 0) {
        _baseTimeUs = nowUs;
    }
    buffer = gst_buffer_make_writable(buffer);
    GST_BUFFER_PTS(buffer) = static_cast<GstClockTime>(nowUs - _baseTimeUs) * GST_USECOND;
    GST_BUFFER_DTS(buffer) = GST_BUFFER_PTS(buffer);
    GST_BUFFER_DURATION(buffer) = GST_CLOCK_TIME_NONE;

    GstFlowReturn ret = GST_FLOW_OK;
    g_signal_emit_by_name(_appsrc, "push-buffer", buffer, &ret);
    gst_buffer_unref(buffer);
    _framesIn++;
}

QString GstLiveStreamer::_encoderDescription(bool hardware) const
{
    const int kbps = qMax(_config.kbps, 30);
    if (hardware) {
        const QString factory = hardwareH264Encoder();
        if (!factory.isEmpty()) {
            return QStringLiteral("%1 name=liveenc bitrate=%2 i-frame-interval=2").arg(factory).arg(kbps * 1000);
        }
    }
    if (elementAvailable("x264enc")) {
        // I420 keeps x264 on a profile every player decodes (other formats give High 4:4:4)
        return QStringLiteral("video/x-raw,format=I420 ! x264enc name=liveenc tune=zerolatency speed-preset=ultrafast "
                              "bitrate=%1 key-int-max=%2 vbv-buf-capacity=1000")
            .arg(kbps).arg(qMax(_config.fps, 5) * 2);
    }
    if (elementAvailable("openh264enc")) {
        return QStringLiteral("video/x-raw,format=I420 ! openh264enc name=liveenc bitrate=%1 gop-size=%2")
            .arg(kbps * 1000).arg(qMax(_config.fps, 5) * 2);
    }
    return QString();
}

QString GstLiveStreamer::_describePipeline(bool hardware) const
{
    const QString sink = QStringLiteral("flvmux name=livemux streamable=true ! rtmp2sink name=livesink location=%1 async=false sync=false")
                             .arg(quoted(_config.url));
    const QString encoder = _encoderDescription(hardware);
    const QString rawCaps = QStringLiteral("video/x-raw,width=%1,height=%2,framerate=%3/1,pixel-aspect-ratio=1/1")
                                .arg(_config.width).arg(_config.height).arg(qMax(_config.fps, 1));

    if (_config.input == InputTestPattern) {
        if (encoder.isEmpty()) {
            return QString();
        }
        return QStringLiteral("videotestsrc is-live=true pattern=smpte ! %1 ! videoconvert ! %2 ! h264parse ! queue ! %3")
            .arg(rawCaps, encoder, sink);
    }

    if (_sourceCaps == nullptr) {
        return QString();
    }
    const GstStructure* structure = gst_caps_get_structure(_sourceCaps, 0);
    const bool h265 = gst_structure_has_name(structure, "video/x-h265");
    const QString source = QStringLiteral("appsrc name=livesrc is-live=true format=time do-timestamp=false min-latency=0 "
                                          "max-bytes=%1 block=false").arg(kMaxQueuedBytes * 2);

    if (_config.height <= 0 && !h265) {
        // Same as camera: the H.264 goes to the server untouched
        return QStringLiteral("%1 ! h264parse ! video/x-h264,stream-format=avc,alignment=au ! queue ! %2").arg(source, sink);
    }

    if (encoder.isEmpty()) {
        return QString();
    }
    return QStringLiteral("%1 ! %2 ! decodebin ! queue leaky=downstream max-size-buffers=2 max-size-bytes=0 max-size-time=0 "
                          "! videoconvert ! videoscale ! videorate drop-only=true ! %3 ! videoconvert ! %4 ! h264parse ! queue ! %5")
        .arg(source, QLatin1String(h265 ? "h265parse" : "h264parse"), rawCaps, encoder, sink);
}

void GstLiveStreamer::_buildPipeline()
{
    {
        QMutexLocker locker(&_feedLock);
        _buildQueued = false;
        if (_pipeline != nullptr) {
            return;
        }
    }
    const int input = _input.load(std::memory_order_acquire);
    if (input == InputNone) {
        return;
    }

    // H.265 cannot go into RTMP / FLV untouched: send it re-encoded at 720p
    if (input != InputTestPattern && _config.height <= 0) {
        QMutexLocker locker(&_feedLock);
        if (_sourceCaps != nullptr && gst_structure_has_name(gst_caps_get_structure(_sourceCaps, 0), "video/x-h265")) {
            _config.width = 1280;
            _config.height = 720;
            _config.fps = 25;
            _config.kbps = 2000;
        }
    }
    const bool reencode = (input == InputTestPattern) || (_config.height > 0);
    if (input == InputTestPattern && _config.height <= 0) {
        _config.width = 1280;
        _config.height = 720;
        _config.fps = 25;
        _config.kbps = 2000;
    }

    bool hardware = reencode && !_hwEncoderFailed && !hardwareH264Encoder().isEmpty();
    QString description;
    {
        QMutexLocker locker(&_feedLock);
        description = _describePipeline(hardware);
    }
    if (description.isEmpty()) {
        _setState(StateError, reencode ? tr("No H.264 encoder in this build") : tr("Unsupported camera video"));
        return;
    }

    GError* error = nullptr;
    GstElement* pipeline = gst_parse_launch(description.toUtf8().constData(), &error);
    if ((pipeline == nullptr || error != nullptr) && hardware) {
        // The hardware encoder element could not be made: use x264
        qCWarning(LiveStreamLog) << "Hardware encoder pipeline failed:" << (error ? error->message : "");
        g_clear_error(&error);
        if (pipeline != nullptr) {
            gst_object_unref(pipeline);
        }
        hardware = false;
        _hwEncoderFailed = true;
        {
            QMutexLocker locker(&_feedLock);
            description = _describePipeline(false);
        }
        pipeline = gst_parse_launch(description.toUtf8().constData(), &error);
    }
    if (pipeline == nullptr || error != nullptr) {
        const QString message = error ? QString::fromUtf8(error->message) : tr("unknown error");
        g_clear_error(&error);
        if (pipeline != nullptr) {
            gst_object_unref(pipeline);
        }
        qCWarning(LiveStreamLog) << "Live stream pipeline failed:" << message << hidePassword(description);
        _setState(StateError, tr("Live stream could not start: %1").arg(message));
        return;
    }

    _usingHwEncoder = hardware;
    qCInfo(LiveStreamLog) << "Live stream pipeline:" << hidePassword(description);
    DhakshaFlightLog::write(QStringLiteral("Live stream: pipeline %1").arg(hidePassword(description)));

    GstElement* appsrc = gst_bin_get_by_name(GST_BIN(pipeline), "livesrc");
    GstElement* sink = gst_bin_get_by_name(GST_BIN(pipeline), "livesink");
    if (sink != nullptr) {
        GstPad* pad = gst_element_get_static_pad(sink, "sink");
        if (pad != nullptr) {
            gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER, _onSinkBuffer, this, nullptr);
            gst_object_unref(pad);
        }
        gst_object_unref(sink);
    }

    GstBus* bus = gst_pipeline_get_bus(GST_PIPELINE(pipeline));
    gst_bus_set_sync_handler(bus, _onBusMessage, this, nullptr);
    gst_object_unref(bus);

    {
        QMutexLocker locker(&_feedLock);
        if (appsrc != nullptr && _sourceCaps != nullptr) {
            g_object_set(appsrc, "caps", _sourceCaps, nullptr);
        }
        _pipeline = pipeline;
        _appsrc = appsrc;
        _generation++;
        _needKeyFrame = true;
        _baseTimeUs = -1;
    }

    _framesIn = 0;
    _bytesOut = 0;
    _buffersOut = 0;
    _lastBytesOut = 0;
    _lastBuffersOut = 0;
    _sinceStart.start();
    _sinceLastOutput.start();
    _setState(StateConnecting, tr("Connecting to the server..."));

    if (gst_element_set_state(pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
        _onPipelineError(tr("the stream pipeline did not start"));
    }
}

void GstLiveStreamer::_teardown()
{
    GstElement* pipeline = nullptr;
    GstElement* appsrc = nullptr;
    {
        QMutexLocker locker(&_feedLock);
        pipeline = _pipeline;
        appsrc = _appsrc;
        _pipeline = nullptr;
        _appsrc = nullptr;
        _buildQueued = false;
        _needKeyFrame = true;
        _baseTimeUs = -1;
    }
    if (pipeline != nullptr) {
        GstBus* bus = gst_pipeline_get_bus(GST_PIPELINE(pipeline));
        gst_bus_set_sync_handler(bus, nullptr, nullptr, nullptr);
        gst_object_unref(bus);
        gst_element_set_state(pipeline, GST_STATE_NULL);
    }
    if (appsrc != nullptr) {
        gst_object_unref(appsrc);
    }
    if (pipeline != nullptr) {
        gst_object_unref(pipeline);
    }
    _usingHwEncoder = false;
}

QString GstLiveStreamer::_hintFor(const QString& error) const
{
    const QString lower = error.toLower();
    if (lower.contains(QLatin1String("resolv")) || lower.contains(QLatin1String("host"))) {
        return tr("Cannot find the server: check the server IP and the internet connection.");
    }
    if (lower.contains(QLatin1String("refused")) || lower.contains(QLatin1String("timed out")) ||
        lower.contains(QLatin1String("timeout")) || lower.contains(QLatin1String("unreachable")) ||
        lower.contains(QLatin1String("failed to connect"))) {
        return tr("Cannot reach the server: check the internet connection and the server IP / port 1935.");
    }
    if (lower.contains(QLatin1String("connection error")) || lower.contains(QLatin1String("closed")) ||
        lower.contains(QLatin1String("reset"))) {
        return (_buffersOut > 2)
            ? tr("The server closed the stream: internet dropped, or another drone uses the same stream name.")
            : tr("The server refused the stream: check the stream name and password.");
    }
    return error;
}

void GstLiveStreamer::_onPipelineError(const QString& message)
{
    if (_state == StateIdle) {
        return;
    }
    qCWarning(LiveStreamLog) << "Live stream error:" << message;
    DhakshaFlightLog::write(QStringLiteral("Live stream: error %1").arg(message));

    const bool encoderFault = _usingHwEncoder && (message.contains(QLatin1String("liveenc")) ||
                                                  message.toLower().contains(QLatin1String("encod")));
    _teardown();

    if (encoderFault && !_hwEncoderFailed) {
        // The phone's hardware encoder failed: carry on with x264 straight away
        _hwEncoderFailed = true;
        DhakshaFlightLog::write(QStringLiteral("Live stream: hardware encoder failed, using x264"));
        if (_config.input == InputTestPattern) {
            _buildPipeline();
        } else {
            _setState(StateWaitingForVideo, tr("Waiting for camera video..."));
        }
        return;
    }

    _input = InputNone;
    _tickTimer.stop();
    _setState(StateError, _hintFor(message));
}

void GstLiveStreamer::_tick()
{
    const quint64 bytes = _bytesOut.load();
    const quint64 buffers = _buffersOut.load();
    const quint64 newBytes = bytes - _lastBytesOut;
    _kbps = static_cast<int>((newBytes * 8) / 1000);
    if (buffers != _lastBuffersOut) {
        _sinceLastOutput.start();
    }
    _lastBytesOut = bytes;
    _lastBuffersOut = buffers;

    switch (_state) {
    case StateConnecting:
        // The sink takes the next buffer only once the previous one reached the server
        if (buffers >= 3) {
            _sinceLive.start();
            _setState(StateLive);
            DhakshaFlightLog::write(QStringLiteral("Live stream: live (%1)")
                                        .arg(_config.height <= 0 ? "camera video unchanged"
                                                                 : (_usingHwEncoder ? "hardware encoder" : "software encoder")));
        } else if (_usingHwEncoder && _framesIn.load() > 0 && buffers == 0 && _sinceStart.elapsed() > kHwEncoderStallMs) {
            // Frames go in but the hardware encoder gives nothing: use x264
            _onPipelineError(QStringLiteral("liveenc: the hardware encoder gives no output"));
            return;
        } else if (_sinceStart.elapsed() > kStallMs) {
            _onPipelineError(QStringLiteral("Connection timed out"));
            return;
        }
        break;
    case StateLive:
        if (_sinceLastOutput.elapsed() > kStallMs) {
            _onPipelineError(QStringLiteral("connection error: the stream stopped moving"));
            return;
        }
        break;
    default:
        break;
    }
    emit statsChanged();
}

void GstLiveStreamer::_setState(State state, const QString& message)
{
    if (state != _state || message != _message) {
        _state = state;
        _message = message;
        emit stateChanged();
    }
}

GstBusSyncReply GstLiveStreamer::_onBusMessage(GstBus* /*bus*/, GstMessage* message, gpointer user_data)
{
    GstLiveStreamer* self = static_cast<GstLiveStreamer*>(user_data);
    QString text;

    switch (GST_MESSAGE_TYPE(message)) {
    case GST_MESSAGE_ERROR: {
        GError* error = nullptr;
        gchar* debug = nullptr;
        gst_message_parse_error(message, &error, &debug);
        text = QStringLiteral("%1: %2").arg(QString::fromUtf8(GST_OBJECT_NAME(GST_MESSAGE_SRC(message))),
                                            error ? QString::fromUtf8(error->message) : QString());
        if (debug != nullptr) {
            // The reason is often only in the debug text, e.g. "Connection refused"
            const QString detail = QString::fromUtf8(debug).section(QLatin1Char('\n'), -1).trimmed();
            if (!detail.isEmpty() && !detail.contains(QLatin1String("location"))) {
                text += QStringLiteral(" (%1)").arg(detail.right(160));
            }
        }
        g_clear_error(&error);
        g_free(debug);
        break;
    }
    case GST_MESSAGE_EOS:
        text = QStringLiteral("connection error: the stream ended");
        break;
    default:
        return GST_BUS_DROP;
    }

    const int generation = self->_generation.load();
    QMetaObject::invokeMethod(self, [self, text, generation]() {
        if (generation == self->_generation.load() && self->_pipeline != nullptr) {
            self->_onPipelineError(text);
        }
    }, Qt::QueuedConnection);
    return GST_BUS_DROP;
}

GstPadProbeReturn GstLiveStreamer::_onSinkBuffer(GstPad* /*pad*/, GstPadProbeInfo* info, gpointer user_data)
{
    GstLiveStreamer* self = static_cast<GstLiveStreamer*>(user_data);
    GstBuffer* buffer = GST_PAD_PROBE_INFO_BUFFER(info);
    if (buffer != nullptr) {
        self->_bytesOut += gst_buffer_get_size(buffer);
        self->_buffersOut++;
    }
    return GST_PAD_PROBE_OK;
}
