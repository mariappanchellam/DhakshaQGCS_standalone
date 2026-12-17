/****************************************************************************
 *
 * DhakshaGroundControl: sends the camera video to a streaming server (RTMP)
 * from inside the app, so no separate DhakshaKey / Termux app is needed.
 *
 * The streamer runs its own GStreamer pipeline, separate from the players on
 * screen, so a server or internet problem never stops the local video:
 *
 *   camera frames --> appsrc --> parse --> [decode --> scale --> rate --> encode] --> flvmux --> rtmp2sink
 *   test pattern  --> videotestsrc ------------------> [scale --> encode] ----------> flvmux --> rtmp2sink
 *
 * Camera frames come from whichever player shows the main camera, without a
 * second connection to the camera (that would double the radio traffic):
 *  - the fast player hands over each Annex B access unit it receives;
 *  - the standard player hands over each buffer entering its tee.
 *
 * "Same as camera" quality forwards H.264 untouched; the other qualities decode,
 * scale and re-encode (the device's hardware H.264 encoder on Android, x264 elsewhere
 * or when the hardware encoder fails).
 *
 ****************************************************************************/

#pragma once

#include <QByteArray>
#include <QElapsedTimer>
#include <QMutex>
#include <QObject>
#include <QString>
#include <QTimer>

#include <atomic>

#include <gst/gst.h>

class GstLiveStreamer : public QObject
{
    Q_OBJECT

public:
    /// Where the streamed pictures come from
    enum Input {
        InputNone = 0,
        InputFastPlayer,        ///< DhakshaNativePlayer access units
        InputStandardPlayer,    ///< GstVideoReceiver tee buffers (main camera receiver only)
        InputTestPattern,       ///< Built-in moving test picture, no camera needed
    };

    enum State {
        StateIdle = 0,
        StateWaitingForVideo,   ///< Pipeline is built at the first key frame of the camera
        StateConnecting,        ///< Pipeline running, nothing delivered to the server yet
        StateLive,
        StateError,
    };
    Q_ENUM(State)

    struct Config {
        QString url;
        Input   input   = InputNone;
        int     width   = 0;    ///< 0 with height 0: forward the camera's H.264 untouched
        int     height  = 0;
        int     fps     = 0;
        int     kbps    = 0;
    };

    static GstLiveStreamer* instance();

    /// Main thread. Replaces any running stream.
    void start(const Config& config);
    /// Main thread.
    void stop();

    State   state       () const { return _state; }
    QString message     () const { return _message; }
    int     kbps        () const { return _kbps; }
    qint64  liveSeconds () const;
    bool    usingHardwareEncoder() const { return _usingHwEncoder; }

    /// Any thread: one Annex B access unit from the fast player.
    static void pushAccessUnit(const QByteArray& accessUnit, bool keyFrame, bool h265);
    /// Any thread: one buffer entering the standard player's tee (pad = tee sink pad).
    static void pushTeeBuffer(GstPad* pad, GstBuffer* buffer);

signals:
    void stateChanged();
    void statsChanged();

private slots:
    void _buildPipeline();
    void _onPipelineError(const QString& message);
    void _tick();

private:
    explicit GstLiveStreamer(QObject* parent = nullptr);
    ~GstLiveStreamer() override;

    void        _feed               (GstBuffer* buffer, GstCaps* caps, bool keyFrame);
    void        _teardown           ();
    void        _setState           (State state, const QString& message = QString());
    QString     _encoderDescription (bool hardware) const;
    QString     _describePipeline   (bool hardware) const;
    QString     _hintFor            (const QString& error) const;

    static GstBusSyncReply      _onBusMessage   (GstBus* bus, GstMessage* message, gpointer user_data);
    static GstPadProbeReturn    _onSinkBuffer   (GstPad* pad, GstPadProbeInfo* info, gpointer user_data);

    Config          _config;
    State           _state          = StateIdle;
    QString         _message;

    QMutex          _feedLock;                      ///< Guards the members below used from streaming threads
    GstElement*     _pipeline       = nullptr;
    GstElement*     _appsrc         = nullptr;
    GstCaps*        _sourceCaps     = nullptr;      ///< Caps of the camera frames, known at the first key frame
    bool            _buildQueued    = false;
    bool            _needKeyFrame   = true;
    gint64          _baseTimeUs     = -1;

    std::atomic<int>        _input      {InputNone};
    std::atomic<quint64>    _framesIn   {0};
    std::atomic<quint64>    _bytesOut   {0};
    std::atomic<quint64>    _buffersOut {0};

    bool            _usingHwEncoder     = false;
    std::atomic<int> _generation{0};    ///< Bumped per pipeline: errors queued by an old pipeline are ignored
    bool            _hwEncoderFailed    = false;    ///< Remembered for this run of the app
    QTimer          _tickTimer;
    QElapsedTimer   _sinceStart;
    QElapsedTimer   _sinceLive;
    QElapsedTimer   _sinceLastOutput;
    quint64         _lastBytesOut       = 0;
    quint64         _lastBuffersOut     = 0;
    int             _kbps               = 0;

    static constexpr int    kTickMs             = 1000;
    static constexpr qint64 kHwEncoderStallMs   = 8000;     ///< No output from the hardware encoder: use x264
    static constexpr qint64 kStallMs            = 15000;    ///< Live stream stopped moving: report and restart
    static constexpr guint64 kMaxQueuedBytes    = 4 * 1024 * 1024;
};
