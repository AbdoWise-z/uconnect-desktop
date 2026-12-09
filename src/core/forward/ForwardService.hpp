#pragma once
// Port forwarding: a device lets chosen devices open TCP connections to
// ports on itself, so ordinary programs (ssh, scp, a database client) work
// between two devices. One instance plays both roles and lives on the
// Session's worker thread.
//
// The wire contract is docs/protocol.md, section 8; keep it in step.
//
//   opener -> acceptor   {"t":"fwd.open", "id":u32, "port":n}
//   acceptor -> opener   {"t":"fwd.ok",  "id", "window":bytes}
//                        {"t":"fwd.err", "id", "code"}
//       code: not_offered | forbidden | not_exposed | refused | timeout |
//             busy | bad_request
//   either way           {"t":"fwd.ack",   "id", "mine", "bytes":n}
//                        {"t":"fwd.eof",   "id", "mine"}
//                        {"t":"fwd.close", "id", "mine"}
//       mine: true when the sender of the message opened the stream
//   data                 [u8 5][u32 id, big-endian][bytes]  a stream the sender opened
//                        [u8 6][u32 id, big-endian][bytes]  a stream the receiver opened
//
// As acceptor it connects only to its own loopback address, and only for a
// peer the Session vouches for (proven identity, forward.connect through its
// special rules) and a port the user exposed.
//
// As opener it listens on this device's loopback address and opens one
// stream per connection. A listener may ask each connection for a token
// first: that is how the command-line tool's `connect` gets a stream nobody
// else on the machine can take, and learns why one could not be opened.
//   client -> listener   <token>\n
//   listener -> client   ok\n   or   err <code>\n   then the stream's bytes

#include <functional>
#include <map>
#include <span>
#include <tuple>
#include <vector>

#include <QByteArray>
#include <QElapsedTimer>
#include <QJsonObject>
#include <QObject>
#include <QSet>
#include <QString>
#include <QVariantList>

#include "uconnect/types.hpp"

class QTcpServer;
class QTimer;

namespace ucd::forward {

class RawSocket;

class ForwardService : public QObject {
    Q_OBJECT
public:
    using SendFn = std::function<bool(const uconnect::DevId&, std::span<const uint8_t>)>;
    // May this peer open streams here? (Proven, and granted forward.connect.)
    using AllowFn = std::function<bool(const uconnect::DevId&)>;
    // Has this peer proven its identity? Asked before opening a stream to it.
    using ProvenFn = std::function<bool(const uconnect::DevId&)>;

    static constexpr qint64 kWindow        = 262144;
    static constexpr qint64 kMinWindow     = 16384;
    static constexpr qint64 kMaxChunk      = 32768;
    static constexpr int    kMaxPerPeer    = 64;
    static constexpr int    kMaxStreams    = 256;
    static constexpr int    kOpenTimeoutMs = 20'000;

    ForwardService(SendFn send, AllowFn allowed, ProvenFn proven, QObject* parent = nullptr);
    ~ForwardService() override;

    // --- acceptor ----------------------------------------------------------
    void setOffered(bool offered);
    void setExposedPorts(const QSet<quint16>& ports);
    // Grants changed: streams whose peer is no longer allowed are closed.
    void policyChanged();
    // Close the streams other devices opened here; all of them, or one peer's.
    void cutAccepted();
    void cutAccepted(const uconnect::DevId& peer);

    // --- opener ------------------------------------------------------------
    // Listens on 127.0.0.1:`localPort` (0: any free port) and forwards each
    // connection to `remotePort` on `peer`. With a token, a connection must
    // present it first and is told the outcome (see the top of this file);
    // `oneShot` closes the listener after its first connection, or after 10 s
    // without one. Returns a handle (> 0), or 0 with `error` set.
    int listen(const uconnect::DevId& peer, quint16 remotePort, quint16 localPort, const QByteArray& token,
               bool oneShot, quint16* boundPort, QString* error);
    // Stops listening. Streams that came through it are closed, except a
    // one-shot listener's: that one connection lives as long as its own
    // local socket, so its last bytes still go out after the asker has left.
    void unlisten(int handle);

    // --- from the Session --------------------------------------------------
    bool handle(const uconnect::DevId& peer, const QJsonObject& message);
    bool handleFrame(const uconnect::DevId& peer, std::span<const uint8_t> message);
    void peerGone(const uconnect::DevId& peer);
    void reset();

    // Live streams, for the interface: a list of maps with "peer" (hex),
    // "port", "incoming" (opened by the other device), "received", "sent"
    // (bytes, as this device sees them) and "seconds".
    QVariantList streams() const;

signals:
    // The set of live streams changed.
    void streamsChanged();
    // A listener was closed by the service itself (the session stopped), not
    // by unlisten(): whoever asked for it should know.
    void listenerClosed(int handle);
    // A stream another device opened here began or ended, or was refused:
    // `action` is "opened", "closed" or "refused"; `detail` the refusal code,
    // or the byte counts of a closed one.
    void activity(const uconnect::DevId& peer, const QString& action, quint16 port, const QString& detail);
    void logMessage(const QString& line);

private:
    // (peer, opened by this device, id)
    using Key = std::tuple<uconnect::DevId, bool, quint32>;

    struct Stream {
        RawSocket*    socket = nullptr;
        quint16       port = 0;
        int           listener = 0;       // the listener it came through, if any
        bool          open = false;       // fwd.ok sent or received
        bool          wantsStatus = false;  // a token connection: told "ok" / "err"
        bool          sentEof = false;
        bool          gotEof = false;
        qint64        window = 0;         // what the other side holds unacknowledged
        qint64        unacked = 0;        // sent, not yet acknowledged
        qint64        held = 0;           // received, not yet written out locally
        qint64        owedAck = 0;        // written out, not yet acknowledged
        qint64        statusBytes = 0;    // of the "ok" line, still on their way out
        qint64        sent = 0;
        qint64        received = 0;
        QElapsedTimer since;
    };

    struct Listener {
        QTcpServer*     server = nullptr;
        uconnect::DevId peer{};
        quint16         remotePort = 0;
        QByteArray      token;
        bool            oneShot = false;
        bool            used    = false;  // a one-shot listener that has its connection
    };

    void onOpen(const uconnect::DevId& peer, const QJsonObject& message);
    void onOk(const uconnect::DevId& peer, const QJsonObject& message);
    void onErr(const uconnect::DevId& peer, const QJsonObject& message);
    void onAck(const uconnect::DevId& peer, const QJsonObject& message);
    void onEof(const uconnect::DevId& peer, const QJsonObject& message);
    void onClose(const uconnect::DevId& peer, const QJsonObject& message);

    void accepted(int handle, qintptr descriptor);
    void openStream(int handle, RawSocket* socket, bool wantsStatus);
    void wire(const Key& key, RawSocket* socket);
    void pump(const Key& key);
    void onWritten(const Key& key, qint64 bytes);
    void sendAck(const Key& key, Stream& s, bool force);
    void maybeDone(const Key& key);
    // Ends a stream. `tell`: send fwd.close. `flush`: let what is queued for
    // the local connection leave first. `clean`: both sides finished, or the
    // local program was told the outcome in words: the local connection is
    // closed normally. Otherwise it is reset, so the local program can tell
    // a stream that was cut from one that finished.
    void end(const Key& key, bool tell, bool flush, bool clean = false);
    // Writes a status line ("ok", "err <code>") to a token connection.
    void status(Stream& s, const QByteArray& line);
    void refuse(const uconnect::DevId& peer, quint32 id, quint16 port, const QString& code);
    void recheckAccepted();
    bool acceptable(const uconnect::DevId& peer, quint16 port, QString* code) const;
    int  acceptedCount(const uconnect::DevId* peer) const;

    void control(const uconnect::DevId& peer, const QJsonObject& message);
    void enqueue(const uconnect::DevId& peer, std::vector<uint8_t> bytes);
    void drain();
    bool backedUp(const uconnect::DevId& peer) const;

    SendFn   send_;
    AllowFn  allowed_;
    ProvenFn proven_;

    bool          offered_ = false;
    QSet<quint16> exposed_;

    std::map<Key, Stream>   streams_;
    std::map<int, Listener> listeners_;
    int                     nextListener_ = 1;
    quint32                 nextId_ = 1;

    // Messages the session's queue had no room for, in order, per peer.
    std::map<uconnect::DevId, std::vector<std::vector<uint8_t>>> backlog_;
    QTimer* retry_ = nullptr;
    // When a refusal was last recorded, per device and reason: a device that
    // keeps asking is recorded once a minute, not once a message.
    std::map<std::pair<uconnect::DevId, QString>, QElapsedTimer> refusalNoted_;
    QTimer* sweep_ = nullptr;
};

}  // namespace ucd::forward
