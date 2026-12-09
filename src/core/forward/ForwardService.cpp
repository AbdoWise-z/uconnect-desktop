#include "ForwardService.hpp"

#include <algorithm>
#include <cmath>
#include <optional>

#include <QHostAddress>
#include <QTcpServer>
#include <QTimer>

#include "core/Hello.hpp"
#include "core/forward/RawSocket.hpp"

namespace ucd::forward {
namespace {

constexpr int    kRetryMs          = 20;
constexpr int    kSweepMs          = 1000;
constexpr int    kPrefaceTimeoutMs = 5000;
constexpr int    kOneShotIdleMs    = 10'000;
constexpr int    kRefusalNoteMs    = 60'000;
constexpr size_t kMaxRefusalNotes  = 4096;
constexpr size_t kMaxQueuedAnswers = 256;
constexpr int    kPumpChunks       = 16;  // per turn of the event loop, per stream
constexpr qint64 kMaxPeerWindow    = 4 * 1024 * 1024;
constexpr size_t kFrameHeader      = 5;

constexpr uint8_t kKindMine   = 5;  // data on a stream the sender opened
constexpr uint8_t kKindYours  = 6;  // data on a stream the receiver opened

QString hex(const uconnect::DevId& id) {
    return QString::fromStdString(uconnect::to_hex(id));
}

// A JSON number that is a whole value in [min, max].
std::optional<qint64> whole(const QJsonValue& v, qint64 min, qint64 max) {
    if (!v.isDouble()) return std::nullopt;
    const double d = v.toDouble();
    if (!(d >= double(min) && d <= double(max)) || std::floor(d) != d) return std::nullopt;
    return qint64(d);
}

std::optional<quint32> streamId(const QJsonObject& message) {
    const auto id = whole(message.value("id"), 1, 0xFFFFFFFFll);
    return id ? std::optional<quint32>(quint32(*id)) : std::nullopt;
}

// A code from the other device, safe to show and to put on a status line.
QString cleanCode(const QString& code) {
    if (code.isEmpty() || code.size() > 32) return QStringLiteral("failed");
    for (const QChar c : code)
        if (!((c >= QLatin1Char('a') && c <= QLatin1Char('z')) || c == QLatin1Char('_')))
            return QStringLiteral("failed");
    return code;
}

std::vector<uint8_t> frame(uint8_t kind, quint32 id, const QByteArray& bytes) {
    std::vector<uint8_t> out(kFrameHeader + size_t(bytes.size()));
    out[0] = kind;
    out[1] = uint8_t(id >> 24);
    out[2] = uint8_t(id >> 16);
    out[3] = uint8_t(id >> 8);
    out[4] = uint8_t(id);
    std::copy(bytes.begin(), bytes.end(), out.begin() + kFrameHeader);
    return out;
}

// Hands each new connection over as a bare descriptor (see RawSocket.hpp).
class Server : public QTcpServer {
public:
    using QTcpServer::QTcpServer;
    std::function<void(qintptr)> onConnection;

protected:
    void incomingConnection(qintptr descriptor) override {
        if (onConnection) onConnection(descriptor);
    }
};

}  // namespace

ForwardService::ForwardService(SendFn send, AllowFn allowed, ProvenFn proven, QObject* parent)
    : QObject(parent), send_(std::move(send)), allowed_(std::move(allowed)), proven_(std::move(proven)),
      retry_(new QTimer(this)), sweep_(new QTimer(this)) {
    retry_->setInterval(kRetryMs);
    connect(retry_, &QTimer::timeout, this, &ForwardService::drain);
    // Streams this device asked for and never heard back about.
    sweep_->setInterval(kSweepMs);
    connect(sweep_, &QTimer::timeout, this, [this] {
        std::vector<Key> late;
        for (const auto& [key, s] : streams_)
            if (std::get<1>(key) && !s.open && s.since.elapsed() > kOpenTimeoutMs) late.push_back(key);
        for (const Key& key : late) {
            auto it = streams_.find(key);
            if (it == streams_.end()) continue;
            const bool told = it->second.wantsStatus;
            emit logMessage(tr("Forwarding to port %1 on %2: no answer")
                                .arg(it->second.port).arg(hex(std::get<0>(key)).left(8)));
            if (told) status(it->second, "err timeout\n");  // may end the stream: `it` is not used after
            end(key, true, true, told);
        }
        if (streams_.empty()) sweep_->stop();
    });
}

ForwardService::~ForwardService() {
    reset();
}

// --- acceptor ----------------------------------------------------------------

void ForwardService::setOffered(bool offered) {
    if (offered_ == offered) return;
    offered_ = offered;
    recheckAccepted();
}

void ForwardService::setExposedPorts(const QSet<quint16>& ports) {
    if (exposed_ == ports) return;
    exposed_ = ports;
    recheckAccepted();
}

void ForwardService::policyChanged() {
    recheckAccepted();
}

void ForwardService::cutAccepted() {
    std::vector<Key> keys;
    for (const auto& [key, s] : streams_)
        if (!std::get<1>(key)) keys.push_back(key);
    for (const Key& key : keys) end(key, true, false);
}

void ForwardService::cutAccepted(const uconnect::DevId& peer) {
    std::vector<Key> keys;
    for (const auto& [key, s] : streams_)
        if (!std::get<1>(key) && std::get<0>(key) == peer) keys.push_back(key);
    for (const Key& key : keys) end(key, true, false);
}

bool ForwardService::acceptable(const uconnect::DevId& peer, quint16 port, QString* code) const {
    const auto no = [code](const char* why) {
        if (code) *code = QString::fromLatin1(why);
        return false;
    };
    if (!offered_) return no("not_offered");
    if (!allowed_(peer)) return no("forbidden");
    if (!exposed_.contains(port)) return no("not_exposed");
    return true;
}

void ForwardService::recheckAccepted() {
    std::vector<Key> keys;
    for (const auto& [key, s] : streams_)
        if (!std::get<1>(key) && !acceptable(std::get<0>(key), s.port, nullptr)) keys.push_back(key);
    for (const Key& key : keys) end(key, true, false);
}

int ForwardService::acceptedCount(const uconnect::DevId* peer) const {
    int n = 0;
    for (const auto& [key, s] : streams_)
        if (!std::get<1>(key) && (!peer || std::get<0>(key) == *peer)) ++n;
    return n;
}

void ForwardService::refuse(const uconnect::DevId& peer, quint32 id, quint16 port, const QString& code) {
    // Any member of the topic can ask, as often as it likes. A device that
    // does not read its answers gets no more of them queued, and its asking
    // is recorded once a minute per reason, so neither memory, the log nor
    // the activity file grows with the number of requests.
    const auto waiting = backlog_.find(peer);
    if (waiting == backlog_.end() || waiting->second.size() < kMaxQueuedAnswers)
        control(peer, {{"t", "fwd.err"}, {"id", double(id)}, {"code", code}});
    if (refusalNoted_.size() >= kMaxRefusalNotes) refusalNoted_.clear();
    QElapsedTimer& noted = refusalNoted_[{peer, code}];
    if (noted.isValid() && noted.elapsed() < kRefusalNoteMs) return;
    noted.start();
    emit activity(peer, QStringLiteral("refused"), port, code);
}

void ForwardService::status(Stream& s, const QByteArray& line) {
    s.statusBytes += line.size();  // not the stream's data: never acknowledged
    s.socket->write(line);
}

void ForwardService::onOpen(const uconnect::DevId& peer, const QJsonObject& message) {
    const auto id = streamId(message);
    if (!id) return;
    const Key key{peer, false, *id};
    if (streams_.count(key)) return;  // a stream of that number is already running
    const auto port = whole(message.value("port"), 1, 65535);
    if (!port) return refuse(peer, *id, 0, QStringLiteral("bad_request"));
    QString code;
    if (!acceptable(peer, quint16(*port), &code)) return refuse(peer, *id, quint16(*port), code);
    if (acceptedCount(&peer) >= kMaxPerPeer || acceptedCount(nullptr) >= kMaxStreams)
        return refuse(peer, *id, quint16(*port), QStringLiteral("busy"));

    Stream s;
    s.port   = quint16(*port);
    s.socket = RawSocket::connectLoopback(s.port, this);
    s.since.start();
    RawSocket* socket = s.socket;
    streams_.emplace(key, s);

    connect(socket, &RawSocket::connected, this, [this, key] {
        auto it = streams_.find(key);
        if (it == streams_.end()) return;
        Stream& st = it->second;
        st.open   = true;
        st.window = kWindow;
        control(std::get<0>(key), {{"t", "fwd.ok"}, {"id", double(std::get<2>(key))}, {"window", double(kWindow)}});
        emit activity(std::get<0>(key), QStringLiteral("opened"), st.port, {});
        emit streamsChanged();
        st.socket->setReading(true);
        pump(key);
    });
    connect(socket, &RawSocket::failed, this, [this, key](bool refused) {
        auto it = streams_.find(key);
        if (it == streams_.end()) return;
        const quint16 p = it->second.port;
        it->second.socket->abort();
        streams_.erase(it);
        refuse(std::get<0>(key), std::get<2>(key), p, refused ? QStringLiteral("refused") : QStringLiteral("timeout"));
    });
    wire(key, socket);
}

// --- opener ------------------------------------------------------------------

int ForwardService::listen(const uconnect::DevId& peer, quint16 remotePort, quint16 localPort,
                           const QByteArray& token, bool oneShot, quint16* boundPort, QString* error) {
    if (remotePort == 0) {
        if (error) *error = tr("Port 0 is not a port.");
        return 0;
    }
    auto* server = new Server(this);
    if (!server->listen(QHostAddress::LocalHost, localPort)) {
        if (error) *error = server->errorString();
        delete server;
        return 0;
    }
    const int handle = nextListener_++;
    Listener l;
    l.server     = server;
    l.peer       = peer;
    l.remotePort = remotePort;
    l.token      = token;
    l.oneShot    = oneShot;
    listeners_.emplace(handle, l);
    server->onConnection = [this, handle](qintptr descriptor) { accepted(handle, descriptor); };
    if (oneShot) {
        QTimer::singleShot(kOneShotIdleMs, server, [this, handle, server] {
            if (server->isListening()) unlisten(handle);  // nobody came
        });
    }
    if (boundPort) *boundPort = server->serverPort();
    return handle;
}

void ForwardService::unlisten(int handle) {
    const auto it = listeners_.find(handle);
    if (it == listeners_.end()) return;
    const bool keepStreams = it->second.oneShot;
    it->second.server->close();
    it->second.server->deleteLater();
    listeners_.erase(it);

    std::vector<Key> keys;
    for (auto& [key, s] : streams_) {
        if (s.listener != handle) continue;
        if (keepStreams) s.listener = 0;
        else keys.push_back(key);
    }
    for (const Key& key : keys) end(key, true, false);
    // Connections that had not presented their token yet.
    for (RawSocket* socket : findChildren<RawSocket*>(Qt::FindDirectChildrenOnly))
        if (socket->property("ucdPreface").toInt() == handle) socket->abort();
}

void ForwardService::accepted(int handle, qintptr descriptor) {
    const auto it = listeners_.find(handle);
    RawSocket* socket = RawSocket::adopt(descriptor, this);
    if (it == listeners_.end()) return socket->abort();
    // A one-shot listener is for one caller. With a token, that is the first
    // connection to present it, not the first to arrive: another local program
    // connecting first must not use the listener up.
    if (it->second.token.isEmpty()) {
        if (it->second.oneShot) {
            it->second.used = true;
            it->second.server->close();
        }
        return openStream(handle, socket, false);
    }

    // The token first, on a line of its own; nothing is forwarded before it.
    socket->setProperty("ucdPreface", handle);
    auto got = std::make_shared<QByteArray>();
    connect(socket, &RawSocket::readable, this, [this, handle, socket, got] {
        const auto l = listeners_.find(handle);
        if (l == listeners_.end()) return socket->abort();
        const qint64 want = l->second.token.size() + 1;
        QByteArray chunk;
        const auto r = socket->read(want - got->size(), &chunk);
        if (r == RawSocket::Read::Nothing) return;
        if (r != RawSocket::Read::Data) return socket->abort();
        got->append(chunk);
        if (got->size() < want) return;
        if (*got != l->second.token + '\n' || l->second.used) return socket->abort();
        if (l->second.oneShot) {
            l->second.used = true;
            l->second.server->close();
        }
        socket->setProperty("ucdPreface", QVariant());
        socket->setReading(false);
        socket->disconnect(this);
        openStream(handle, socket, true);
    });
    QTimer::singleShot(kPrefaceTimeoutMs, socket, [socket] {
        if (socket->property("ucdPreface").isValid()) socket->abort();
    });
    socket->setReading(true);
}

void ForwardService::openStream(int handle, RawSocket* socket, bool wantsStatus) {
    const auto l = listeners_.find(handle);
    if (l == listeners_.end()) return socket->abort();
    const uconnect::DevId peer = l->second.peer;
    // Whatever is typed into the stream goes to that device: it must be the
    // one it says it is.
    if (!proven_(peer)) {
        if (wantsStatus) socket->write("err not_connected\n");
        emit logMessage(tr("Forwarding to %1 is not possible now: it is not connected, or has not proven its identity")
                            .arg(hex(peer).left(8)));
        return socket->finish(wantsStatus);
    }
    quint32 id = 0;
    do {
        id = nextId_++;
    } while (id == 0 || streams_.count(Key{peer, true, id}));
    const Key key{peer, true, id};

    Stream s;
    s.socket      = socket;
    s.port        = l->second.remotePort;
    s.listener    = handle;
    s.wantsStatus = wantsStatus;
    s.since.start();
    streams_.emplace(key, s);
    wire(key, socket);
    if (!sweep_->isActive()) sweep_->start();
    control(peer, {{"t", "fwd.open"}, {"id", double(id)}, {"port", double(s.port)}});
}

void ForwardService::onOk(const uconnect::DevId& peer, const QJsonObject& message) {
    const auto id = streamId(message);
    if (!id) return;
    const Key key{peer, true, *id};
    const auto it = streams_.find(key);
    if (it == streams_.end() || it->second.open) return;
    Stream& s = it->second;
    const auto window = whole(message.value("window"), 0, qint64(1) << 53);
    if (!window || *window < kMinWindow) {
        const bool told = s.wantsStatus;
        if (told) status(s, "err bad_request\n");
        return end(key, true, true, told);
    }
    s.window = std::min(*window, kMaxPeerWindow);
    s.open   = true;
    if (s.wantsStatus) {
        status(s, "ok\n");
        if (!streams_.count(key)) return;  // the write failed and ended it: `s` is gone
    }
    emit streamsChanged();
    s.socket->setReading(true);
    pump(key);
}

void ForwardService::onErr(const uconnect::DevId& peer, const QJsonObject& message) {
    const auto id = streamId(message);
    if (!id) return;
    const Key key{peer, true, *id};
    const auto it = streams_.find(key);
    if (it == streams_.end() || it->second.open) return;
    const QString code = cleanCode(message.value("code").toString());
    emit logMessage(tr("Forwarding to port %1 on %2 was refused: %3")
                        .arg(it->second.port).arg(hex(peer).left(8), code));
    const bool told = it->second.wantsStatus;
    if (told) status(it->second, "err " + code.toLatin1() + '\n');
    end(key, false, true, told);
}

// --- both ----------------------------------------------------------------------

bool ForwardService::handle(const uconnect::DevId& peer, const QJsonObject& message) {
    const QString t = message.value("t").toString();
    if (!t.startsWith(QLatin1String("fwd."))) return false;
    if (t == QLatin1String("fwd.open")) onOpen(peer, message);
    else if (t == QLatin1String("fwd.ok")) onOk(peer, message);
    else if (t == QLatin1String("fwd.err")) onErr(peer, message);
    else if (t == QLatin1String("fwd.ack")) onAck(peer, message);
    else if (t == QLatin1String("fwd.eof")) onEof(peer, message);
    else if (t == QLatin1String("fwd.close")) onClose(peer, message);
    return true;  // ours, known or not
}

bool ForwardService::handleFrame(const uconnect::DevId& peer, std::span<const uint8_t> message) {
    if (message.empty() || (message[0] != kKindMine && message[0] != kKindYours)) return false;
    if (message.size() < kFrameHeader) return true;
    const quint32 id = quint32(message[1]) << 24 | quint32(message[2]) << 16 | quint32(message[3]) << 8 | message[4];
    // The sender's "mine" is this device's "yours".
    const Key key{peer, message[0] == kKindYours, id};
    const auto it = streams_.find(key);
    if (it == streams_.end()) return true;  // the tail of a stream already closed
    Stream& s = it->second;
    const qint64 n = qint64(message.size() - kFrameHeader);
    // Data before fwd.ok or after fwd.eof, or more than the window allows.
    if (!s.open || s.gotEof || n > kMaxChunk || s.held + s.owedAck + n > kWindow) {
        emit logMessage(tr("Forwarding: %1 broke the stream's rules; closed it").arg(hex(peer).left(8)));
        end(key, true, false);
        return true;
    }
    if (n == 0) return true;
    s.held += n;
    s.received += n;
    s.socket->write(QByteArray(reinterpret_cast<const char*>(message.data() + kFrameHeader), n));
    return true;
}

void ForwardService::onAck(const uconnect::DevId& peer, const QJsonObject& message) {
    const auto id = streamId(message);
    if (!id || !message.value("mine").isBool()) return;
    const Key key{peer, !message.value("mine").toBool(), *id};
    const auto it = streams_.find(key);
    if (it == streams_.end()) return;
    const auto bytes = whole(message.value("bytes"), 0, qint64(1) << 53);
    if (!bytes) return;
    it->second.unacked = std::max<qint64>(0, it->second.unacked - *bytes);
    if (it->second.open && !it->second.sentEof) {
        it->second.socket->setReading(true);
        pump(key);
    }
}

void ForwardService::onEof(const uconnect::DevId& peer, const QJsonObject& message) {
    const auto id = streamId(message);
    if (!id || !message.value("mine").isBool()) return;
    const Key key{peer, !message.value("mine").toBool(), *id};
    const auto it = streams_.find(key);
    if (it == streams_.end() || !it->second.open || it->second.gotEof) return;
    it->second.gotEof = true;
    it->second.socket->shutdownWrite();  // once what is queued has left
    maybeDone(key);
}

void ForwardService::onClose(const uconnect::DevId& peer, const QJsonObject& message) {
    const auto id = streamId(message);
    if (!id || !message.value("mine").isBool()) return;
    const Key key{peer, !message.value("mine").toBool(), *id};
    if (streams_.count(key)) end(key, false, true);
}

void ForwardService::wire(const Key& key, RawSocket* socket) {
    connect(socket, &RawSocket::readable, this, [this, key] { pump(key); });
    connect(socket, &RawSocket::written, this, [this, key](qint64 bytes) { onWritten(key, bytes); });
    connect(socket, &RawSocket::broken, this, [this, key] {
        if (streams_.count(key)) end(key, true, false);
    });
}

// Moves what the local connection has to say into the stream, as far as the
// window and the session's queue allow.
void ForwardService::pump(const Key& key) {
    const auto it = streams_.find(key);
    if (it == streams_.end()) return;
    Stream& s = it->second;
    if (!s.open || s.sentEof) return;
    const uconnect::DevId& peer = std::get<0>(key);
    for (int i = 0; i < kPumpChunks; ++i) {
        const qint64 room = s.window - s.unacked;
        if (room <= 0 || backedUp(peer)) {
            s.socket->setReading(false);  // an ack, or the queue draining, turns it back on
            return;
        }
        QByteArray chunk;
        switch (s.socket->read(std::min(room, kMaxChunk), &chunk)) {
            case RawSocket::Read::Data:
                s.unacked += chunk.size();
                s.sent += chunk.size();
                enqueue(peer, frame(std::get<1>(key) ? kKindMine : kKindYours, std::get<2>(key), chunk));
                break;
            case RawSocket::Read::Nothing:
                s.socket->setReading(true);
                return;
            case RawSocket::Read::End:
                s.sentEof = true;
                control(peer, {{"t", "fwd.eof"}, {"id", double(std::get<2>(key))}, {"mine", std::get<1>(key)}});
                maybeDone(key);
                return;
            case RawSocket::Read::Error:
                end(key, true, false);
                return;
        }
    }
    s.socket->setReading(true);  // more to read: after the event loop has had a turn
}

void ForwardService::onWritten(const Key& key, qint64 bytes) {
    const auto it = streams_.find(key);
    if (it == streams_.end()) return;
    Stream& s = it->second;
    // The "ok" line of a token connection is not the stream's data.
    const qint64 status = std::min(s.statusBytes, bytes);
    s.statusBytes -= status;
    bytes -= status;
    if (bytes <= 0) return;
    s.held = std::max<qint64>(0, s.held - bytes);
    s.owedAck += bytes;
    sendAck(key, s, s.held == 0);
    maybeDone(key);
}

void ForwardService::sendAck(const Key& key, Stream& s, bool force) {
    if (s.owedAck <= 0 || s.gotEof) return;  // after its eof the sender no longer counts
    if (!force && s.owedAck < kWindow / 4) return;
    control(std::get<0>(key), {{"t", "fwd.ack"}, {"id", double(std::get<2>(key))}, {"mine", std::get<1>(key)},
                               {"bytes", double(s.owedAck)}});
    s.owedAck = 0;
}

// Both sides have finished sending and everything has been delivered here.
void ForwardService::maybeDone(const Key& key) {
    const auto it = streams_.find(key);
    if (it == streams_.end()) return;
    const Stream& s = it->second;
    if (s.sentEof && s.gotEof && s.held == 0) end(key, false, true, true);
}

void ForwardService::end(const Key& key, bool tell, bool flush, bool clean) {
    const auto it = streams_.find(key);
    if (it == streams_.end()) return;
    const Stream s = it->second;
    streams_.erase(it);
    const auto& [peer, mine, id] = key;
    if (tell) control(peer, {{"t", "fwd.close"}, {"id", double(id)}, {"mine", mine}});
    s.socket->disconnect(this);
    if (clean) s.socket->finish(true);
    else if (flush) s.socket->finish(false);
    else s.socket->abort();
    if (!mine && s.open)
        emit activity(peer, QStringLiteral("closed"), s.port,
                      tr("%1 bytes in, %2 bytes out").arg(s.received).arg(s.sent));
    emit streamsChanged();
}

void ForwardService::peerGone(const uconnect::DevId& peer) {
    backlog_.erase(peer);
    std::vector<Key> keys;
    for (const auto& [key, s] : streams_)
        if (std::get<0>(key) == peer) keys.push_back(key);
    for (const Key& key : keys) {
        auto it = streams_.find(key);
        const bool told = it != streams_.end() && it->second.wantsStatus && !it->second.open;
        if (told) status(it->second, "err not_connected\n");
        end(key, false, true, told);
    }
}

void ForwardService::reset() {
    backlog_.clear();
    refusalNoted_.clear();
    retry_->stop();
    std::vector<int> handles;
    for (const auto& [handle, l] : listeners_) handles.push_back(handle);
    for (const int handle : handles) {
        unlisten(handle);
        emit listenerClosed(handle);
    }
    std::vector<Key> keys;
    for (const auto& [key, s] : streams_) keys.push_back(key);
    for (const Key& key : keys) end(key, false, false);
}

QVariantList ForwardService::streams() const {
    QVariantList out;
    for (const auto& [key, s] : streams_) {
        if (!s.open) continue;
        out.push_back(QVariantMap{
            {"peer", hex(std::get<0>(key))},
            {"port", s.port},
            {"incoming", !std::get<1>(key)},
            {"received", s.received},
            {"sent", s.sent},
            {"seconds", s.since.elapsed() / 1000},
        });
    }
    return out;
}

// --- sending -----------------------------------------------------------------
// The session's queue towards a peer can be full. Nothing of a stream may be
// dropped or overtaken, so what does not fit waits here, in order, and the
// peer's streams stop reading until it has gone.

void ForwardService::control(const uconnect::DevId& peer, const QJsonObject& message) {
    enqueue(peer, encodeControl(message));
}

void ForwardService::enqueue(const uconnect::DevId& peer, std::vector<uint8_t> bytes) {
    const auto it = backlog_.find(peer);
    if (it == backlog_.end() && send_(peer, bytes)) return;
    backlog_[peer].push_back(std::move(bytes));
    if (!retry_->isActive()) retry_->start();
}

bool ForwardService::backedUp(const uconnect::DevId& peer) const {
    return backlog_.count(peer) != 0;
}

void ForwardService::drain() {
    std::vector<uconnect::DevId> cleared;
    for (auto& [peer, queue] : backlog_) {
        size_t sent = 0;
        while (sent < queue.size() && send_(peer, queue[sent])) ++sent;
        queue.erase(queue.begin(), queue.begin() + ptrdiff_t(sent));
        if (queue.empty()) cleared.push_back(peer);
    }
    for (const auto& peer : cleared) backlog_.erase(peer);
    if (backlog_.empty()) retry_->stop();
    for (const auto& peer : cleared) {
        std::vector<Key> keys;
        for (const auto& [key, s] : streams_)
            if (std::get<0>(key) == peer && s.open && !s.sentEof) keys.push_back(key);
        for (const Key& key : keys) pump(key);
    }
}

}  // namespace ucd::forward
