#pragma once
// One local TCP connection of a forwarded stream (docs/protocol.md, section
// 8), on the native socket API rather than QTcpSocket.
//
// QTcpSocket cannot keep a connection half open: when the other end stops
// sending, Qt closes the whole socket, and it has no way to stop sending
// while still reading. Forwarding needs both ("fwd.eof"): a program that
// sends its request, closes its side and then reads the answer is ordinary.
//
// Reading is pulled, not pushed, so the owner takes only what the stream's
// window has room for: readable() says there may be something, read() takes
// up to a limit, and setReading(false) stops the notifications meanwhile.
//
// Lives on the thread that created it, which must run a Qt event loop.

#include <QByteArray>
#include <QObject>

class QSocketNotifier;
class QTimer;

namespace ucd::forward {

class RawSocket : public QObject {
    Q_OBJECT
public:
    // Takes over a connected socket, as QTcpServer::incomingConnection gives it.
    static RawSocket* adopt(qintptr descriptor, QObject* parent);
    // Connects to `port` on this device's loopback address: IPv4, then IPv6
    // if nothing listens there. connected() or failed() follows.
    static RawSocket* connectLoopback(quint16 port, QObject* parent);
    ~RawSocket() override;

    enum class Read { Data, Nothing, End, Error };
    // Up to `max` bytes that have arrived. End: the other end has finished
    // sending (once; Nothing afterwards). Error: the connection is broken.
    Read read(qint64 max, QByteArray* out);
    void setReading(bool on);

    // Queues bytes; written() reports them as they leave.
    void   write(const QByteArray& bytes);
    qint64 pending() const { return pending_; }
    // Whether the connection was reset, also after its end was read: nothing
    // else reports a reset that arrives once reading is over and nothing is
    // queued.
    bool wasReset() const;
    // Stop sending once everything queued has left; reading goes on.
    void shutdownWrite();
    // Send what is queued, then end the connection and delete this object.
    // clean: an ordinary close, which the other end reads as "finished".
    // Otherwise a reset, so the program at the other end can tell that what
    // it got was cut short.
    void finish(bool clean = true);
    // Reset the connection now and delete this object.
    void abort();

    bool isConnected() const { return connected_; }

signals:
    void connected();
    // refused: nothing listens there. Otherwise no answer in time.
    void failed(bool refused);
    void readable();
    void written(qint64 bytes);
    // The connection broke while sending.
    void broken();

private:
    explicit RawSocket(QObject* parent);
    bool start(bool v6, quint16 port);
    void attach();
    void onWritable();
    void flush();
    void closeNow(bool reset = false);

    qintptr          fd_ = -1;
    QSocketNotifier* readNotifier_ = nullptr;
    QSocketNotifier* writeNotifier_ = nullptr;
    QTimer*          timer_ = nullptr;  // connecting, then finishing
    QList<QByteArray> queue_;
    qint64           queueOffset_ = 0;  // bytes of queue_.first() already sent
    qint64           pending_ = 0;
    quint16          port_ = 0;
    bool             connected_ = false;
    bool             connecting_ = false;
    bool             triedV6_ = false;
    bool             reading_ = false;
    bool             readEnded_ = false;
    bool             shutdownWanted_ = false;
    bool             shutdownDone_ = false;
    bool             finishing_ = false;
    bool             finishReset_ = false;
    bool             dead_ = false;
};

}  // namespace ucd::forward
