#include "RawSocket.hpp"

#include <cstring>

#include <QSocketNotifier>
#include <QTimer>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace ucd::forward {
namespace {

constexpr int kConnectTimeoutMs = 10'000;
constexpr int kFinishTimeoutMs  = 10'000;

#ifdef _WIN32
using NativeSocket = SOCKET;
constexpr int kSendFlags = 0;

void initSockets() {
    static const bool once = [] {
        WSADATA data;
        return WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }();
    Q_UNUSED(once);
}
bool wouldBlock() {
    const int e = WSAGetLastError();
    return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS || e == WSAEINTR;
}
void closeNative(qintptr fd) { closesocket(NativeSocket(fd)); }
bool setNonBlocking(qintptr fd) {
    u_long on = 1;
    return ioctlsocket(NativeSocket(fd), FIONBIO, &on) == 0;
}
void shutdownSend(qintptr fd) { shutdown(NativeSocket(fd), SD_SEND); }
bool validSocket(NativeSocket s) { return s != INVALID_SOCKET; }
#else
using NativeSocket = int;
#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

void initSockets() {}
bool wouldBlock() { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINPROGRESS || errno == EINTR; }
void closeNative(qintptr fd) { ::close(int(fd)); }
bool setNonBlocking(qintptr fd) {
    const int flags = fcntl(int(fd), F_GETFL, 0);
    return flags >= 0 && fcntl(int(fd), F_SETFL, flags | O_NONBLOCK) == 0;
}
void shutdownSend(qintptr fd) { ::shutdown(int(fd), SHUT_WR); }
bool validSocket(NativeSocket s) { return s >= 0; }
#endif

void tune(qintptr fd) {
    // Interactive traffic (a shell's keystrokes) must not wait for more.
    int one = 1;
    setsockopt(NativeSocket(fd), IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof one);
#ifdef SO_NOSIGPIPE
    // Writing to a connection the other end reset must be an error, not a signal.
    setsockopt(NativeSocket(fd), SOL_SOCKET, SO_NOSIGPIPE, reinterpret_cast<const char*>(&one), sizeof one);
#endif
}

// A notifier may be retired from inside its own activated(), so it is
// switched off now and deleted from the event loop.
void retire(QSocketNotifier*& notifier) {
    if (!notifier) return;
    notifier->setEnabled(false);
    notifier->deleteLater();
    notifier = nullptr;
}

}  // namespace

RawSocket::RawSocket(QObject* parent) : QObject(parent), timer_(new QTimer(this)) {
    initSockets();
    timer_->setSingleShot(true);
}

RawSocket::~RawSocket() {
    closeNow();
}

RawSocket* RawSocket::adopt(qintptr descriptor, QObject* parent) {
    auto* s = new RawSocket(parent);
    s->fd_ = descriptor;
    setNonBlocking(s->fd_);
    tune(s->fd_);
    s->connected_ = true;
    s->attach();
    return s;
}

RawSocket* RawSocket::connectLoopback(quint16 port, QObject* parent) {
    auto* s = new RawSocket(parent);
    s->port_ = port;
    connect(s->timer_, &QTimer::timeout, s, [s] {
        if (!s->connecting_) return;
        s->closeNow();
        emit s->failed(false);
    });
    s->timer_->start(kConnectTimeoutMs);
    // Reported from the event loop, so the caller can connect its slots first.
    QTimer::singleShot(0, s, [s] {
        if (s->dead_) return;
        if (!s->start(false, s->port_)) {
            s->triedV6_ = true;
            if (!s->start(true, s->port_)) {
                s->closeNow();
                emit s->failed(true);
            }
        }
    });
    return s;
}

// Begins a non-blocking connect. False if it failed outright.
bool RawSocket::start(bool v6, quint16 port) {
    if (fd_ != -1) {
        retire(writeNotifier_);
        closeNative(fd_);
        fd_ = -1;
    }
    const NativeSocket s = ::socket(v6 ? AF_INET6 : AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (!validSocket(s)) return false;
    fd_ = qintptr(s);
    setNonBlocking(fd_);
    tune(fd_);

    int rc;
    if (v6) {
        sockaddr_in6 a{};
        a.sin6_family = AF_INET6;
        a.sin6_port   = htons(port);
        a.sin6_addr   = in6addr_loopback;
        rc = ::connect(s, reinterpret_cast<const sockaddr*>(&a), sizeof a);
    } else {
        sockaddr_in a{};
        a.sin_family      = AF_INET;
        a.sin_port        = htons(port);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        rc = ::connect(s, reinterpret_cast<const sockaddr*>(&a), sizeof a);
    }
    if (rc != 0 && !wouldBlock()) return false;

    connecting_    = true;
    writeNotifier_ = new QSocketNotifier(fd_, QSocketNotifier::Write, this);
    connect(writeNotifier_, &QSocketNotifier::activated, this, &RawSocket::onWritable);
    return true;
}

void RawSocket::attach() {
    readNotifier_ = new QSocketNotifier(fd_, QSocketNotifier::Read, this);
    readNotifier_->setEnabled(reading_);
    connect(readNotifier_, &QSocketNotifier::activated, this, [this] {
        if (reading_ && !dead_) emit readable();
    });
    if (!writeNotifier_) {
        writeNotifier_ = new QSocketNotifier(fd_, QSocketNotifier::Write, this);
        connect(writeNotifier_, &QSocketNotifier::activated, this, &RawSocket::onWritable);
    }
    writeNotifier_->setEnabled(false);
}

void RawSocket::onWritable() {
    if (dead_) return;
    if (connecting_) {
        int       error = 0;
        socklen_t len   = sizeof error;
        getsockopt(NativeSocket(fd_), SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &len);
        connecting_ = false;
        if (error != 0) {
            // Nothing on 127.0.0.1: the service may listen on ::1 only.
            if (!triedV6_) {
                triedV6_ = true;
                if (start(true, port_)) return;
            }
            closeNow();
            emit failed(true);
            return;
        }
        timer_->stop();
        connected_ = true;
        attach();
        emit connected();
        if (!dead_ && pending_ > 0) flush();
        return;
    }
    flush();
}

RawSocket::Read RawSocket::read(qint64 max, QByteArray* out) {
    if (dead_ || !connected_) return Read::Error;
    if (readEnded_ || max <= 0) return Read::Nothing;
    out->resize(max);
    const auto n = ::recv(NativeSocket(fd_), out->data(), size_t(max), 0);
    if (n > 0) {
        out->resize(n);
        return Read::Data;
    }
    out->clear();
    if (n == 0) {
        readEnded_ = true;
        if (readNotifier_) readNotifier_->setEnabled(false);
        return Read::End;
    }
    return wouldBlock() ? Read::Nothing : Read::Error;
}

void RawSocket::setReading(bool on) {
    reading_ = on;
    if (readNotifier_) readNotifier_->setEnabled(on && !readEnded_ && !dead_);
}

void RawSocket::write(const QByteArray& bytes) {
    if (dead_ || shutdownWanted_ || bytes.isEmpty()) return;
    queue_.push_back(bytes);
    pending_ += bytes.size();
    if (connected_) flush();
}

void RawSocket::flush() {
    if (dead_ || !connected_) return;
    qint64 sent = 0;
    while (!queue_.isEmpty()) {
        const QByteArray& head = queue_.first();
        const auto n = ::send(NativeSocket(fd_), head.constData() + queueOffset_, size_t(head.size() - queueOffset_),
                              kSendFlags);
        if (n < 0) {
            if (wouldBlock()) break;
            pending_ -= sent;
            closeNow();
            emit broken();
            return;
        }
        sent += n;
        queueOffset_ += n;
        if (queueOffset_ == head.size()) {
            queue_.removeFirst();
            queueOffset_ = 0;
        }
    }
    pending_ -= sent;
    if (writeNotifier_) writeNotifier_->setEnabled(!queue_.isEmpty());
    if (queue_.isEmpty() && shutdownWanted_ && !shutdownDone_) {
        shutdownDone_ = true;
        shutdownSend(fd_);
    }
    if (sent > 0) emit written(sent);
    if (!dead_ && finishing_ && queue_.isEmpty()) {
        closeNow(finishReset_);
        deleteLater();
    }
}

bool RawSocket::wasReset() const {
    if (dead_ || fd_ == -1) return true;
    int       error = 0;
    socklen_t len   = sizeof error;
    if (getsockopt(NativeSocket(fd_), SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &len) == 0 && error != 0)
        return true;
    char byte;
    const auto n = ::recv(NativeSocket(fd_), &byte, 1, MSG_PEEK);
    return n < 0 && !wouldBlock();
}

void RawSocket::shutdownWrite() {
    if (dead_ || shutdownWanted_) return;
    shutdownWanted_ = true;
    if (connected_ && queue_.isEmpty()) {
        shutdownDone_ = true;
        shutdownSend(fd_);
    }
}

void RawSocket::finish(bool clean) {
    if (dead_ || !connected_ || queue_.isEmpty()) {
        closeNow(!clean);
        deleteLater();
        return;
    }
    finishing_   = true;
    finishReset_ = !clean;
    setReading(false);
    disconnect(this, nullptr, nullptr, nullptr);  // nobody is listening any more
    connect(timer_, &QTimer::timeout, this, &RawSocket::abort);
    timer_->start(kFinishTimeoutMs);
}

void RawSocket::abort() {
    closeNow(true);
    deleteLater();
}

void RawSocket::closeNow(bool reset) {
    if (reset && connected_ && fd_ != -1) {
        // Linger 0: closing sends a reset instead of an orderly end.
        struct linger now {};
        now.l_onoff  = 1;
        now.l_linger = 0;
        setsockopt(NativeSocket(fd_), SOL_SOCKET, SO_LINGER, reinterpret_cast<const char*>(&now), sizeof now);
    }
    dead_       = true;
    connected_  = false;
    connecting_ = false;
    retire(readNotifier_);
    retire(writeNotifier_);
    if (fd_ != -1) {
        closeNative(fd_);
        fd_ = -1;
    }
    queue_.clear();
    pending_ = 0;
}

}  // namespace ucd::forward
