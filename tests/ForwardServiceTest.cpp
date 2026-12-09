// Port forwarding between two real Sessions through a local rendezvous
// server: A opens streams, B exposes ports (docs/protocol.md, section 8).
#include <QtTest>
#include <QCryptographicHash>
#include <QRandomGenerator>
#include <QTcpServer>
#include <thread>

#include "core/Session.hpp"
#include "core/forward/RawSocket.hpp"
#include "rendezvous.hpp"

using namespace ucd;
using namespace ucd::forward;
using namespace std::chrono_literals;

namespace {

// A connection the test drives: what arrived, and whether the other end
// finished or the connection broke.
struct Conn : QObject {
    RawSocket* socket = nullptr;
    QByteArray in;
    bool       ended = false;
    bool       failed = false;
    bool       reading = true;

    explicit Conn(RawSocket* s, QObject* parent = nullptr) : QObject(parent), socket(s) {
        connect(s, &RawSocket::readable, this, &Conn::drain);
        connect(s, &RawSocket::broken, this, [this] { failed = true; });
        connect(s, &RawSocket::failed, this, [this] { failed = true; });
        s->setReading(true);
    }
    void drain() {
        if (!reading) return socket->setReading(false);
        for (;;) {
            QByteArray chunk;
            const auto r = socket->read(65536, &chunk);
            if (r == RawSocket::Read::Data) { in += chunk; continue; }
            if (r == RawSocket::Read::End) ended = true;
            if (r == RawSocket::Read::Error) failed = true;
            return;
        }
    }
    void resume() { reading = true; socket->setReading(true); drain(); }
    bool over() const { return ended || failed; }
};

// A service on this machine's loopback for B to expose.
class Target : public QTcpServer {
public:
    enum Mode { Echo, CountToEnd, Hold };
    Mode mode = Echo;
    QList<Conn*> conns;

    explicit Target(Mode m) : mode(m) { listen(QHostAddress::LocalHost, 0); }

protected:
    void incomingConnection(qintptr descriptor) override {
        auto* c = new Conn(RawSocket::adopt(descriptor, this), this);
        conns << c;
        if (mode == Hold) { c->reading = false; c->socket->setReading(false); return; }
        connect(c->socket, &RawSocket::readable, c, [this, c] {
            if (mode == Echo) {
                if (!c->in.isEmpty()) { c->socket->write(c->in); c->in.clear(); }
                if (c->ended) c->socket->shutdownWrite();
            } else if (c->ended && !c->property("answered").toBool()) {
                // Only once the client has finished sending: how much it sent.
                c->setProperty("answered", true);
                c->socket->write(QByteArray::number(c->in.size()) + '\n');
                c->socket->shutdownWrite();
            }
        });
    }
};

quint16 unusedPort() {
    QTcpServer probe;
    probe.listen(QHostAddress::LocalHost, 0);
    return probe.serverPort();  // closed again when `probe` goes
}

QByteArray randomBytes(qsizetype n) {
    QByteArray out(n, Qt::Uninitialized);
    QRandomGenerator::global()->fillRange(reinterpret_cast<quint32*>(out.data()), n / 4);
    return out;
}

}  // namespace

class ForwardServiceTest : public QObject {
    Q_OBJECT

    std::unique_ptr<uconnect::server::Rendezvous> server_;
    std::jthread     serverThread_;
    Session*         a_ = nullptr;  // opens streams
    Session*         b_ = nullptr;  // exposes ports
    Identity         ia_ = Identity::generate(), ib_ = Identity::generate();
    uconnect::DevId  devA_{}, devB_{};
    QStringList      activity_;
    QString          idA_, idB_;
    int              proven_ = 0;

    void grant(bool special, bool viaDefaults = false) {
        AccessPolicy p;
        if (special) p.special.insert(keyToHex(ia_.publicKey()), {perm::ForwardConnect});
        if (viaDefaults) p.defaults = {perm::ForwardConnect};
        b_->setAccessPolicy(p);
    }
    // B as it is at the start of each test: forwarding on, A allowed.
    void restore(const QSet<quint16>& ports) {
        b_->setLocalHello({"B", "test", ServiceForward});
        grant(true);
        b_->forward()->setExposedPorts(ports);
    }
    Conn* dial(quint16 remotePort, const QByteArray& token = {}) {
        quint16 local = 0;
        QString error;
        const int handle = a_->forward()->listen(devB_, remotePort, 0, token, false, &local, &error);
        if (handle == 0) { qWarning() << error; return nullptr; }
        handles_ << handle;
        auto* socket = RawSocket::connectLoopback(local, this);
        return new Conn(socket, this);
    }
    // What a token connection is told first: "ok" or "err <code>".
    QByteArray status(quint16 remotePort) {
        const QByteArray token = "0123456789abcdef0123456789abcdef";
        Conn* c = dial(remotePort, token);
        if (!c) return "no listener";
        c->socket->write(token + '\n');
        if (!QTest::qWaitFor([&] { return c->in.contains('\n') || c->over(); }, 30000)) return "nothing";
        return c->in.left(c->in.indexOf('\n'));
    }
    QList<int> handles_;

private slots:
    void initTestCase() {
        uconnect::server::RendezvousConfig config;
        config.port = 0;
        server_ = std::make_unique<uconnect::server::Rendezvous>(config);
        QVERIFY(server_->open());
        serverThread_ = std::jthread([this](std::stop_token stop) {
            while (!stop.stop_requested()) server_->poll_once(5ms);
        });
        a_ = new Session(this);
        b_ = new Session(this);
        a_->setIdentity(ia_);
        b_->setIdentity(ib_);
        a_->setLocalHello({"A", "test", ServiceNone});
        restore({});
        connect(a_, &Session::snapshotChanged, this, [this](const auto& s) { if (!s.selfId.isEmpty()) idA_ = s.selfId; });
        connect(b_, &Session::snapshotChanged, this, [this](const auto& s) { if (!s.selfId.isEmpty()) idB_ = s.selfId; });
        connect(a_, &Session::peersChanged, this, [this](const auto& peers) {
            for (const auto& p : peers) if (p.identityState == "verified" && p.stateCode == 3) proven_ |= 1;
        });
        connect(b_, &Session::peersChanged, this, [this](const auto& peers) {
            for (const auto& p : peers) if (p.identityState == "verified" && p.stateCode == 3) proven_ |= 2;
        });
        connect(b_, &Session::forwardActivity, this,
                [this](const QString&, const QString&, const QString&, const QString& action, int port, const QString& detail) {
                    activity_ << QStringLiteral("%1 %2 %3").arg(action).arg(port).arg(detail);
                });
        const auto creds = uconnect::TopicCreds::generate_keyed();
        Session::Options options{QString::fromStdString("127.0.0.1:" + std::to_string(server_->port())),
                                 QString::fromStdString(creds.to_uri())};
        a_->start(options);
        b_->start(options);
        QTRY_VERIFY_WITH_TIMEOUT(proven_ == 3, 30000);
        QTRY_VERIFY_WITH_TIMEOUT(!idA_.isEmpty() && !idB_.isEmpty(), 5000);
        devA_ = *uconnect::from_hex<uconnect::kDevIdLen>(idA_.toStdString());
        devB_ = *uconnect::from_hex<uconnect::kDevIdLen>(idB_.toStdString());
    }

    void cleanup() {
        for (const int h : handles_) a_->forward()->unlisten(h);
        handles_.clear();
        QTRY_VERIFY_WITH_TIMEOUT(a_->forward()->streams().isEmpty() && b_->forward()->streams().isEmpty(), 10000);
    }

    void cleanupTestCase() {
        a_->stop();
        b_->stop();
        serverThread_.request_stop();
        serverThread_.join();
    }

    void bytesGoThereAndBack() {
        Target target(Target::Echo);
        restore({target.serverPort()});
        Conn* c = dial(target.serverPort());
        QVERIFY(c);
        c->socket->write("hello over uconnect");
        QTRY_COMPARE_WITH_TIMEOUT(c->in, QByteArray("hello over uconnect"), 15000);
        QVERIFY(!c->over());
        const auto atB = b_->forward()->streams();
        QCOMPARE(atB.size(), 1);
        QCOMPARE(atB[0].toMap()["incoming"].toBool(), true);
        QCOMPARE(atB[0].toMap()["port"].toInt(), int(target.serverPort()));
        QCOMPARE(a_->forward()->streams()[0].toMap()["incoming"].toBool(), false);
        QVERIFY2(activity_.contains(QStringLiteral("opened %1 ").arg(target.serverPort())), qPrintable(activity_.join(" | ")));
    }

    void aLargeTransferArrivesIntact() {
        Target target(Target::Echo);
        restore({target.serverPort()});
        Conn* c = dial(target.serverPort());
        QVERIFY(c);
        const QByteArray sent = randomBytes(24 * 1024 * 1024);
        c->socket->write(sent);
        QVERIFY(QTest::qWaitFor([&] { return c->in.size() >= sent.size() || c->over(); }, 90000));
        QCOMPARE(c->in.size(), sent.size());
        QCOMPARE(QCryptographicHash::hash(c->in, QCryptographicHash::Sha256),
                 QCryptographicHash::hash(sent, QCryptographicHash::Sha256));
    }

    void oneSideCanFinishWhileTheOtherAnswers() {
        Target target(Target::CountToEnd);
        restore({target.serverPort()});
        Conn* c = dial(target.serverPort());
        QVERIFY(c);
        c->socket->write(QByteArray(300000, 'x'));
        c->socket->shutdownWrite();  // done sending; the answer comes only now
        QTRY_VERIFY_WITH_TIMEOUT(c->ended, 20000);
        QCOMPARE(c->in, QByteArray("300000\n"));
        QVERIFY(!c->failed);
        // Both sides finished: the stream is gone without anyone closing it.
        QTRY_VERIFY_WITH_TIMEOUT(b_->forward()->streams().isEmpty() && a_->forward()->streams().isEmpty(), 5000);
    }

    void aTokenConnectionIsToldTheOutcome() {
        Target target(Target::Echo);
        restore({target.serverPort()});
        QCOMPARE(status(target.serverPort()), QByteArray("ok"));

        const quint16 dead = unusedPort();
        restore({dead});
        QCOMPARE(status(dead), QByteArray("err refused"));

        restore({});
        QCOMPARE(status(target.serverPort()), QByteArray("err not_exposed"));

        restore({target.serverPort()});
        b_->setLocalHello({"B", "test", ServiceNone});
        QCOMPARE(status(target.serverPort()), QByteArray("err not_offered"));
    }

    void onlySpecialRulesGrantIt() {
        Target target(Target::Echo);
        restore({target.serverPort()});
        grant(false);
        QCOMPARE(status(target.serverPort()), QByteArray("err forbidden"));
        // The defaults listing it changes nothing: any holder of the invite
        // link gets the defaults.
        grant(false, true);
        QCOMPARE(status(target.serverPort()), QByteArray("err forbidden"));
        QVERIFY2(activity_.contains(QStringLiteral("refused %1 forbidden").arg(target.serverPort())),
                 qPrintable(activity_.join(" | ")));
        // Asked twice, recorded once: a device that keeps asking cannot fill
        // the log or the activity file.
        QCOMPARE(activity_.count(QStringLiteral("refused %1 forbidden").arg(target.serverPort())), 1);
        grant(true);
        QCOMPARE(status(target.serverPort()), QByteArray("ok"));
    }

    void aOneShotListenerWaitsForItsToken() {
        Target target(Target::Echo);
        restore({target.serverPort()});
        const QByteArray token = "0123456789abcdef0123456789abcdef";
        quint16 local = 0;
        QString error;
        const int handle = a_->forward()->listen(devB_, target.serverPort(), 0, token, true, &local, &error);
        QVERIFY2(handle, qPrintable(error));
        handles_ << handle;
        // Another local program gets there first, without the token.
        Conn* stranger = new Conn(RawSocket::connectLoopback(local, this), this);
        stranger->socket->write("ffffffffffffffffffffffffffffffff\nhello");
        QTRY_VERIFY_WITH_TIMEOUT(stranger->over(), 10000);
        QVERIFY(target.conns.isEmpty());
        // The caller the listener was made for still gets in ...
        Conn* c = new Conn(RawSocket::connectLoopback(local, this), this);
        c->socket->write(token + "\nping");
        QTRY_COMPARE_WITH_TIMEOUT(c->in, QByteArray("ok\nping"), 30000);
        // ... and is the only one: the listener is closed after it.
        Conn* late = new Conn(RawSocket::connectLoopback(local, this), this);
        late->socket->write(token + "\nping");
        QTRY_VERIFY_WITH_TIMEOUT(late->over(), 10000);
        QVERIFY(late->in.isEmpty());
        // Its stream outlives the listener (the tool that asked may be gone);
        // it ends when the caller does.
        c->socket->abort();
        QTRY_VERIFY_WITH_TIMEOUT(a_->forward()->streams().isEmpty() && b_->forward()->streams().isEmpty(), 10000);
    }

    void aDeviceGetsSixtyFourStreams() {
        Target target(Target::Echo);
        restore({target.serverPort()});
        for (int i = 0; i < 64; ++i) QCOMPARE(status(target.serverPort()), QByteArray("ok"));
        QCOMPARE(status(target.serverPort()), QByteArray("err busy"));
    }

    void aWrongTokenGetsNothing() {
        Target target(Target::Echo);
        restore({target.serverPort()});
        Conn* c = dial(target.serverPort(), "0123456789abcdef0123456789abcdef");
        QVERIFY(c);
        c->socket->write("ffffffffffffffffffffffffffffffff\nhello");
        QTRY_VERIFY_WITH_TIMEOUT(c->over(), 10000);
        QVERIFY(c->in.isEmpty());
        QVERIFY(target.conns.isEmpty());
    }

    void withdrawingTheGrantCutsTheStream() {
        Target target(Target::Echo);
        restore({target.serverPort()});
        Conn* c = dial(target.serverPort());
        QVERIFY(c);
        c->socket->write("ping");
        QTRY_COMPARE_WITH_TIMEOUT(c->in, QByteArray("ping"), 15000);
        grant(false);
        QTRY_VERIFY_WITH_TIMEOUT(c->over(), 10000);
        // A cut, not an ending: the local program sees a reset, so it cannot
        // take what it got for the whole of it.
        QVERIFY(c->failed);
        QVERIFY(!c->ended);
        QTRY_VERIFY_WITH_TIMEOUT(target.conns.size() == 1 && target.conns[0]->over(), 10000);
        QVERIFY(target.conns[0]->failed);
    }

    void removingThePortCutsTheStream() {
        Target target(Target::Echo);
        restore({target.serverPort()});
        Conn* c = dial(target.serverPort());
        QVERIFY(c);
        c->socket->write("ping");
        QTRY_COMPARE_WITH_TIMEOUT(c->in, QByteArray("ping"), 15000);
        b_->forward()->setExposedPorts({});
        QTRY_VERIFY_WITH_TIMEOUT(c->over(), 10000);
    }

    void aSlowReaderHoldsTheSenderBack() {
        Target target(Target::Hold);  // accepts, reads nothing
        restore({target.serverPort()});
        Conn* c = dial(target.serverPort());
        QVERIFY(c);
        const QByteArray sent = randomBytes(48 * 1024 * 1024);
        c->socket->write(sent);
        const auto sentSoFar = [&] {
            const auto list = a_->forward()->streams();
            return list.isEmpty() ? qint64(-1) : list[0].toMap()["sent"].toLongLong();
        };
        // It settles: the stream carries what the far side's socket buffers
        // took plus one window, and then waits.
        qint64 last = -2;
        QVERIFY(QTest::qWaitFor([&] {
            const qint64 now = sentSoFar();
            const bool still = now == last && now > 0;
            last = now;
            QTest::qWait(700);
            return still;
        }, 30000));
        QVERIFY2(last < sent.size() / 2, qPrintable(QString("sent %1 of %2 to a reader that reads nothing").arg(last).arg(sent.size())));
        QCOMPARE(target.conns.size(), 1);
        // The reader wakes up: everything arrives, in order.
        target.conns[0]->resume();
        QVERIFY(QTest::qWaitFor([&] { return target.conns[0]->in.size() >= sent.size() || c->over(); }, 90000));
        QCOMPARE(QCryptographicHash::hash(target.conns[0]->in, QCryptographicHash::Sha256),
                 QCryptographicHash::hash(sent, QCryptographicHash::Sha256));
    }

    void manyStreamsAtOnce() {
        Target target(Target::Echo);
        restore({target.serverPort()});
        QList<Conn*> conns;
        QList<QByteArray> sent;
        for (int i = 0; i < 12; ++i) {
            conns << dial(target.serverPort());
            QVERIFY(conns.back());
            sent << randomBytes(512 * 1024);
            conns.back()->socket->write(sent.back());
        }
        QVERIFY(QTest::qWaitFor([&] {
            for (int i = 0; i < conns.size(); ++i)
                if (conns[i]->in.size() < sent[i].size() && !conns[i]->over()) return false;
            return true;
        }, 60000));
        for (int i = 0; i < conns.size(); ++i) QCOMPARE(conns[i]->in, sent[i]);
    }

    // Last: it ends B's session.
    void theSessionEndingClosesTheConnections() {
        Target target(Target::Echo);
        restore({target.serverPort()});
        Conn* c = dial(target.serverPort());
        QVERIFY(c);
        c->socket->write("ping");
        QTRY_COMPARE_WITH_TIMEOUT(c->in, QByteArray("ping"), 15000);
        b_->stop();
        QTRY_VERIFY_WITH_TIMEOUT(c->over(), 20000);
        QTRY_VERIFY_WITH_TIMEOUT(target.conns.size() == 1 && target.conns[0]->over(), 5000);
        // With B gone, a new connection is told so at once.
        QCOMPARE(status(target.serverPort()), QByteArray("err not_connected"));
    }
};

QTEST_GUILESS_MAIN(ForwardServiceTest)
#include "ForwardServiceTest.moc"
