// SPDX-License-Identifier: GPL-2.0-only
// Unit and integration tests for the client core.
//
// The integration half drives a real Session against tools/mock-bridge.mjs
// over real sockets (plain HTTP, self-signed TLS and mutual TLS), so it
// needs `node` and, for the TLS cases, `openssl` on PATH. Without them
// those cases are skipped, not failed.

#include "core/BridgeClient.h"
#include "core/BridgeLinks.h"
#include "core/Crypto.h"
#include "core/Files.h"
#include "core/Flow.h"
#include "core/Markdown.h"
#include "core/Math.h"
#include "core/Models.h"
#include "core/Profile.h"
#include "core/SecretStore.h"
#include "core/Session.h"
#include "core/SseParser.h"
#include "core/Store.h"
#include "mesh/DeviceExec.h"
#include "mesh/MeshService.h"
#include "mesh/Platform.h"
#include "mesh/ScreenControl.h"
#include "mesh/ReleaseInstall.h"
#include "mesh/SelfUpdate.h"
#include "mesh/ServiceInstall.h"

#if defined(Q_OS_WIN)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

#include <QCryptographicHash>
#include <QJSEngine>
#include <QJsonDocument>
#include <QProcess>
#include <QSignalSpy>
#include <QXmlStreamReader>
#include <QSslSocket>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>

using namespace talos;
using namespace Qt::StringLiterals;

namespace {

QJsonObject fixture(const char *name)
{
    QFile f(QStringLiteral(TALOS_TEST_DATA "/") + QLatin1StringView(name));
    if (!f.open(QIODevice::ReadOnly))
        return {};
    return QJsonDocument::fromJson(f.readAll()).object();
}

/// A mock bridge process plus a side channel to poke and inspect it.
class Mock
{
public:
    ~Mock() { stop(); }

    bool start(const QStringList &extra, const QString &dir)
    {
        const QString node = QStandardPaths::findExecutable(u"node"_s);
        if (node.isEmpty())
            return false;
        QStringList args{QStringLiteral(TALOS_TEST_DATA "/../../tools/mock-bridge.mjs"),
                         u"--slow"_s, u"3"_s, u"--dir"_s, dir};
        if (!extra.contains(u"--port"_s))
            args << u"--port"_s << u"0"_s;
        args += extra;
        m_proc.setProgram(node);
        m_proc.setArguments(args);
        m_proc.setProcessChannelMode(QProcess::ForwardedErrorChannel);
        m_proc.start();
        if (!m_proc.waitForStarted(5000) || !m_proc.waitForReadyRead(15'000))
            return false;
        info = QJsonDocument::fromJson(m_proc.readLine()).object();
        return info["port"_L1].toInt() > 0;
    }

    void stop()
    {
        if (m_proc.state() == QProcess::NotRunning)
            return;
        m_proc.kill();
        m_proc.waitForFinished(3000);
    }

    Profile profile() const
    {
        Profile p = Profile::defaults();
        p.local = false;
        p.host = u"127.0.0.1"_s;
        p.port = info["port"_L1].toInt();
        p.tls = info["scheme"_L1].toString() == "https"_L1;
        p.token = info["token"_L1].toString();
        p.name = u"mock"_s;
        return p;
    }

    QByteArray p12() const
    {
        const QString path = info["p12"_L1].toString();
        if (path.isEmpty())
            return {};
        QFile f(path);
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
    }

    /// Talk to the mock's test hooks, trusting its certificate outright.
    QJsonObject call(const QString &path, const QJsonValue &body = {})
    {
        Profile p = profile();
        p.clientP12 = p12();
        p.clientP12Password = info["p12Password"_L1].toString();
        BridgeClient client(p);
        QJsonObject out;
        bool done = false;
        const auto cb = [&](const ApiResult &r) {
            out = r.json;
            out["__ok"_L1] = r.ok();
            done = true;
        };
        if (body.isUndefined() || body.isNull()) {
            client.get(path, {}, cb);
        } else if (body.isArray()) {
            // The client's post() takes an object; arrays go up one by one.
            for (const auto &v : body.toArray()) {
                done = false;
                client.post(path, v.toObject(), cb);
                [&] { QTRY_VERIFY_WITH_TIMEOUT(done, 10'000); }();
            }
            return out;
        } else {
            client.post(path, body.toObject(), cb);
        }
        [&] { QTRY_VERIFY_WITH_TIMEOUT(done, 10'000); }();
        return out;
    }

    void emitEvent(const QJsonObject &event) { call(u"/__emit"_s, event); }
    QJsonObject state() { return call(u"/__state"_s); }

    QJsonObject info;

private:
    QProcess m_proc;
};

bool haveOpenssl()
{
    return !QStandardPaths::findExecutable(u"openssl"_s).isEmpty();
}

} // namespace

class CoreTest : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase()
    {
        if (QSslSocket::availableBackends().contains(u"openssl"_s))
            QSslSocket::setActiveBackend(u"openssl"_s);
    }

    // ── Pure logic ──────────────────────────────────────────────────────────

    void hostInput_data()
    {
        QTest::addColumn<QString>("raw");
        QTest::addColumn<QString>("host");
        QTest::addColumn<int>("port");
        QTest::addColumn<int>("tls");
        QTest::newRow("bare ip") << "192.168.1.20" << "192.168.1.20" << -1 << -1;
        QTest::newRow("host:port") << "talon.lan:19880" << "talon.lan" << 19880 << -1;
        QTest::newRow("https url") << " https://talon.example.com/ " << "talon.example.com" << -1 << 1;
        QTest::newRow("url with path") << "http://10.0.0.5:8080/health?x=1" << "10.0.0.5" << 8080 << 0;
        QTest::newRow("bracketed v6") << "[::1]:19880" << "::1" << 19880 << -1;
        QTest::newRow("bare v6") << "fe80::1" << "fe80::1" << -1 << -1;
        QTest::newRow("userinfo dropped") << "https://evil@good.example:444" << "good.example" << 444 << 1;
        QTest::newRow("bad port kept in host") << "host:99999" << "host:99999" << -1 << -1;
    }

    void hostInput()
    {
        QFETCH(QString, raw);
        const HostInput in = parseHostInput(raw);
        QTEST(in.host, "host");
        QTEST(in.port, "port");
        QTEST(in.tls, "tls");
    }

    void baseUrlOmitsDefaultPort()
    {
        Profile p;
        p.host = u"talon.example.com"_s;
        p.tls = true;
        p.port = 443;
        QCOMPARE(p.baseUrl(), u"https://talon.example.com"_s);
        p.port = 19880;
        QCOMPARE(p.baseUrl(), u"https://talon.example.com:19880"_s);
        p.host = u"::1"_s;
        QCOMPARE(p.baseUrl(), u"https://[::1]:19880"_s);
    }

    void fingerprints()
    {
        const QString hex = QString(64, u'a');
        QCOMPARE(normalizeFingerprint(u"AA:"_s.repeated(32).chopped(1)), hex);
        QCOMPARE(normalizeFingerprint(u"not a fingerprint"_s), QString());
        QCOMPARE(normalizeFingerprint(hex.chopped(1)), QString());
        QVERIFY(formatFingerprint(hex).startsWith(u"AA:AA:"_s));
    }

    void pairLinks()
    {
        const QString fp = QString(64, u'b');
        // https must pin a certificate.
        auto p = profileFromPairLink(u"talon://pair?u=https%3A%2F%2Ftalon.example.com&t=tok&f="_s + fp);
        QVERIFY(p.has_value());
        QCOMPARE(p->host, u"talon.example.com"_s);
        QCOMPARE(p->port, 443);
        QCOMPARE(p->token, u"tok"_s);
        QCOMPARE(p->fingerprint, fp);
        QVERIFY(!p->local);
        QVERIFY(!p->pinObserved); // named by the link, not yet seen on the wire
        QVERIFY(!profileFromPairLink(u"talon://pair?u=https%3A%2F%2Ftalon.example.com&t=tok"_s));

        // Plain http only on a private address.
        QVERIFY(profileFromPairLink(u"talon:pair?u=http://192.168.1.20:19880&t=tok"_s));
        QVERIFY(!profileFromPairLink(u"talon://pair?u=http://example.com:19880&t=tok"_s));
        QVERIFY(!profileFromPairLink(u"talon://pair?u=http://router.lan&t=tok"_s));

        // No scheme, wrong target, look-alike hosts.
        QVERIFY(!profileFromPairLink(u"talon://pair?u=192.168.1.20&t=tok"_s));
        QVERIFY(!profileFromPairLink(u"talon://unpair?u=http://192.168.1.20"_s));
        QVERIFY(!profileFromPairLink(u"https://example.com/pair?u=http://192.168.1.20"_s));
        QVERIFY(!profileFromPairLink(u"talon://pair?u=http://192.168.1.20%2540evil.example&t=x"_s));

        QCOMPARE(findPairLink(u"paste this: talon://pair?u=http://10.0.0.2&t=a now"_s),
                 u"talon://pair?u=http://10.0.0.2&t=a"_s);
        QVERIFY(findPairLink(u"nothing here"_s).isEmpty());
        QVERIFY(isPairPageUrl(u"https://talon.example.com/pair?grant=abc"_s));
        QVERIFY(!isPairPageUrl(u"https://talon.example.com/pair"_s));
    }

    void privateAddresses()
    {
        QVERIFY(isPrivateAddress(u"127.0.0.1"_s));
        QVERIFY(isPrivateAddress(u"10.1.2.3"_s));
        QVERIFY(isPrivateAddress(u"172.20.0.1"_s));
        QVERIFY(isPrivateAddress(u"192.168.0.9"_s));
        QVERIFY(isPrivateAddress(u"fd00::1"_s));
        QVERIFY(!isPrivateAddress(u"172.32.0.1"_s));
        QVERIFY(!isPrivateAddress(u"8.8.8.8"_s));
        QVERIFY(!isPrivateAddress(u"nas.local"_s));
    }

    void credentialsAndRedaction()
    {
        const QJsonObject auth = fixture("auth_v1.json");
        for (const auto &v : auth["sampleCredentials"_L1].toArray())
            QVERIFY(isDeviceCredential(v.toString()));
        for (const auto &v : auth["sampleSharedTokens"_L1].toArray())
            QVERIFY(!isDeviceCredential(v.toString()));

        const QString cred = auth["sampleCredentials"_L1].toArray().first().toString();
        const QString text = u"GET https://h/events?token=hunter2&x=1 Bearer abc.def "_s + cred;
        const QString clean = redactSecrets(text);
        QVERIFY(!clean.contains(u"hunter2"_s));
        QVERIFY(!clean.contains(u"abc.def"_s));
        QVERIFY(!clean.contains(cred));
        QVERIFY(clean.contains(u"x=1"_s));
    }

    void sseParser()
    {
        SseParser p;
        // Split mid-line, mid-UTF-8 and between CR and LF.
        const QByteArray stream =
            ": ping\n\nretry: 3000\n\ndata: {\"a\":1}\n\ndata: one\r\ndata: two\r\n\r\n"
            "event: x\ndata:{\"k\":\"é\"}\n\ndatax: nope\n\n";
        QByteArrayList got;
        for (int i = 0; i < stream.size(); i += 3)
            got += p.feed(stream.mid(i, 3));
        QCOMPARE(got.size(), 3);
        QCOMPARE(got.at(0), QByteArray("{\"a\":1}"));
        QCOMPARE(got.at(1), QByteArray("one\ntwo"));
        QCOMPARE(got.at(2), QByteArray("{\"k\":\"é\"}"));
        // An unterminated event is not delivered.
        QVERIFY(p.feed("data: partial\n").isEmpty());
    }

    void markdownLoadsNothing()
    {
        const auto prose = [](const QString &text) {
            return markdown::split(text).value(0).toMap().value(u"text"_s).toString();
        };
        // An image is something the text item would fetch; a link is
        // something the reader may choose to open.
        QCOMPARE(prose(u"See ![a chart](https://example.org/c.png \"t\") here"_s),
                 u"See [a chart](https://example.org/c.png) here"_s);
        QCOMPARE(prose(u"![](https://example.org/?q=secret)"_s),
                 u"[image](https://example.org/?q=secret)"_s);
        // HTML is shown, not rendered.
        QCOMPARE(prose(u"a <img src=\"https://example.org/x\"> b</p>"_s),
                 u"a &lt;img src=\"https://example.org/x\"> b&lt;/p>"_s);
        // What isn't markup stays as written: comparisons, autolinks, and
        // anything inside inline code.
        QCOMPARE(prose(u"1 < 2 and <https://example.org> ok"_s),
                 u"1 < 2 and <https://example.org> ok"_s);
        QCOMPARE(prose(u"use `<img>` and ``![x](y)`` literally"_s),
                 u"use `<img>` and ``![x](y)`` literally"_s);
        QCOMPARE(prose(u"an unclosed ` then <b>"_s), u"an unclosed ` then &lt;b>"_s);
        // Fenced code is a separate block and is never touched.
        const QVariantList blocks = markdown::split(u"```html\n<img src=x>\n```"_s);
        QCOMPARE(blocks.value(0).toMap().value(u"code"_s).toString(), u"<img src=x>"_s);
    }

    void markdownAsWritten()
    {
        const auto prose = [](const QString &text) {
            return markdown::split(text).value(0).toMap().value(u"text"_s).toString();
        };
        // Each line of a message stays a line, and underscores emphasise
        // the way they do everywhere else rather than underline.
        QCOMPARE(prose(u"_All models_\n`5h  ██  42%` resets in 2h"_s),
                 u"*All models*  \n`5h  ██  42%` resets in 2h"_s);
        QCOMPARE(prose(u"__bold__, snake_case_name, `_code_`, https://x.org/a_b_c "
                       "and [l](http://x/_y_)"_s),
                 u"**bold**, snake_case_name, `_code_`, https://x.org/a_b_c "
                 "and [l](http://x/_y_)"_s);
        QCOMPARE(prose(u"a_ stray _ one"_s), u"a_ stray _ one"_s);
        // Tables, headings and lists are left to Markdown.
        QCOMPARE(prose(u"| a | b |\n|---|---|\n| 1 | 2 |"_s), u"| a | b |\n|---|---|\n| 1 | 2 |"_s);
        QCOMPARE(prose(u"Title\n====="_s), u"Title\n====="_s);
        QCOMPARE(prose(u"# Head\nbody"_s), u"# Head\nbody"_s);
        QCOMPARE(prose(u"Steps:\n- one\n  more\n- two"_s), u"Steps:\n- one  \n  more\n- two"_s);
    }

    void mathAsText()
    {
        QCOMPARE(math::toUnicode(u"\\alpha^2 + \\frac{1}{n}"_s), u"α² + 1/n"_s);
        QCOMPARE(math::toUnicode(u"\\frac{a+b}{2c} \\leq \\sqrt{x_1^2 + x_2^2}"_s),
                 u"(a+b)/2c ≤ √(x₁² + x₂²)"_s);
        QCOMPARE(math::toUnicode(u"\\sum_{i=1}^{n} i = \\frac{n(n+1)}{2}"_s),
                 u"∑ᵢ₌₁ⁿ i = (n(n+1))/2"_s);
        QCOMPARE(math::toUnicode(u"x \\in \\mathbb{R}, \\; f\\colon A \\to B"_s),
                 u"x ∈ ℝ, f: A → B"_s);
        QCOMPARE(math::toUnicode(u"e^{i\\pi} + 1 = 0"_s), u"e^(iπ) + 1 = 0"_s);
        QCOMPARE(math::toUnicode(u"\\text{speed} = \\sin\\theta"_s), u"speed = sinθ"_s);
        // Malformed input is read as far as it goes, never thrown away.
        QCOMPARE(math::toUnicode(u"a } b \\frac{1"_s), u"a b 1/"_s);

        const auto prose = [](const QString &text) {
            return markdown::split(text).value(0).toMap().value(u"text"_s).toString();
        };
        QCOMPARE(prose(u"so $x^2 \\geq 0$ holds"_s), u"so x² ≥ 0 holds"_s);
        QCOMPARE(prose(u"so \\(a \\times b\\) holds"_s), u"so a × b holds"_s);
        // Money is not mathematics.
        QCOMPARE(prose(u"it costs $5 and $10 each"_s), u"it costs $5 and $10 each"_s);
        QCOMPARE(prose(u"pay $20"_s), u"pay $20"_s);
        // Nor is anything in code.
        QCOMPARE(prose(u"run `echo $HOME$PATH` now"_s), u"run `echo $HOME$PATH` now"_s);

        const QVariantList blocks = markdown::split(
            u"Before\n$$\nE = mc^2\n$$\nafter \n\\[ a \\neq b \\]"_s);
        QCOMPARE(blocks.size(), 4);
        QCOMPARE(blocks.at(1).toMap().value(u"type"_s).toString(), u"math"_s);
        QCOMPARE(blocks.at(1).toMap().value(u"text"_s).toString(), u"E = mc²"_s);
        QCOMPARE(blocks.at(3).toMap().value(u"text"_s).toString(), u"a ≠ b"_s);
        QCOMPARE(markdown::split(u"$$ a^2 $$"_s).value(0).toMap().value(u"text"_s).toString(),
                 u"a²"_s);
    }

    void flowcharts()
    {
        flow::Chart chart = flow::parse(
            u"flowchart TD\n"
            "  A[Start] --> B{Is it ok?}\n"
            "  B -->|yes| C(Ship it)\n"
            "  B -- no --> D[\"Fix: it\"]\n"
            "  D -.-> B\n"
            "  C --> E((Done)); style A fill:#f00\n"
            "  %% a comment\n"
            "  X & Y ==> E\n"_s);
        QVERIFY(chart.valid);
        QVERIFY(!chart.horizontal);
        QCOMPARE(chart.nodes.size(), 7);
        QCOMPARE(chart.nodes.at(1).text, u"Is it ok?"_s);
        QCOMPARE(chart.nodes.at(1).shape, flow::Node::Diamond);
        QCOMPARE(chart.nodes.at(3).text, u"Fix: it"_s);
        QCOMPARE(chart.nodes.at(4).shape, flow::Node::Circle);
        QCOMPARE(chart.edges.size(), 7);
        QCOMPARE(chart.edges.at(1).label, u"yes"_s);
        QCOMPARE(chart.edges.at(2).label, u"no"_s);
        QVERIFY(chart.edges.at(3).dotted);
        QVERIFY(chart.edges.at(5).thick);

        flow::layout(chart, [](const QString &text) { return QSizeF(8.0 * text.size(), 16); });
        // The loop D -> B does not push B below D for ever: ranks follow
        // the arrows once, and every node gets a place inside the drawing.
        QCOMPARE(chart.nodes.at(0).rank, 0);
        QVERIFY(chart.nodes.at(2).rank > chart.nodes.at(1).rank);
        for (const flow::Node &node : chart.nodes) {
            QVERIFY(node.rect.isValid());
            QVERIFY(QRectF(QPointF(0, 0), chart.size).contains(node.rect));
        }
        for (int i = 0; i < chart.nodes.size(); ++i) {
            for (int j = i + 1; j < chart.nodes.size(); ++j)
                QVERIFY(!chart.nodes.at(i).rect.intersects(chart.nodes.at(j).rect));
        }

        QVERIFY(flow::parse(u"graph LR; A-->B"_s).horizontal);
        // Other kinds of diagram are left as their source.
        QVERIFY(!flow::parse(u"sequenceDiagram\n Alice->>Bob: hi"_s).valid);
        QVERIFY(!flow::parse(u"not a diagram at all"_s).valid);
        QVERIFY(!flow::parse(QString()).valid);
    }

    void markdownBlocks()
    {
        const QVariantList blocks = markdown::split(
            u"Intro `inline```` not a fence\n\n```cpp\nint x;\n```\ntail\n~~~\nopen"_s);
        QCOMPARE(blocks.size(), 4);
        QCOMPARE(blocks.at(0).toMap().value(u"type"_s).toString(), u"text"_s);
        QCOMPARE(blocks.at(1).toMap().value(u"lang"_s).toString(), u"cpp"_s);
        QCOMPARE(blocks.at(1).toMap().value(u"code"_s).toString(), u"int x;"_s);
        QVERIFY(blocks.at(1).toMap().value(u"closed"_s).toBool());
        QCOMPARE(blocks.at(2).toMap().value(u"text"_s).toString(), u"tail"_s);
        // Mid-stream: a fence still open is a code block, not stray backticks.
        QVERIFY(!blocks.at(3).toMap().value(u"closed"_s).toBool());
        QCOMPARE(blocks.at(3).toMap().value(u"code"_s).toString(), u"open"_s);

        // Prose is cut into the paragraphs it is made of, so a reply that
        // is streaming in only ever relays its last one. A list stays whole
        // across the gaps between its items and the text set under them,
        // and so does a quotation.
        const auto texts = [](const QString &text) {
            QStringList out;
            for (const QVariant &b : markdown::split(text))
                out << b.toMap().value(u"text"_s).toString();
            return out;
        };
        QCOMPARE(texts(u"# Title\n\nFirst.\nStill first.\n\n\nSecond."_s),
                 (QStringList{u"# Title"_s, u"First.  \nStill first."_s, u"Second."_s}));
        QCOMPARE(texts(u"Steps:\n1. one\n\n2. two\n\n   under two\n\nAfter."_s),
                 (QStringList{u"Steps:\n1. one\n\n2. two\n\n   under two"_s, u"After."_s}));
        QCOMPARE(texts(u"> a\n\n> b\n\nplain\n\n- x\n\n- y"_s),
                 (QStringList{u"> a\n\n> b"_s, u"plain"_s, u"- x\n\n- y"_s}));
        // "*emphasis*" and "1984." begin no list.
        QCOMPARE(texts(u"*a*\n\n*b*"_s), (QStringList{u"*a*"_s, u"*b*"_s}));
        // A link defined at the foot serves the whole text: it stays one.
        QCOMPARE(texts(u"See [the docs][1].\n\nMore.\n\n[1]: https://example.org"_s).size(), 1);

        // A longer fence may contain a shorter one.
        const QVariantList nested = markdown::split(u"````md\n```js\nx\n```\n````"_s);
        QCOMPARE(nested.size(), 1);
        QCOMPARE(nested.first().toMap().value(u"code"_s).toString(), u"```js\nx\n```"_s);

        const QString speech = markdown::toSpeech(u"# Title\n**Bold** [link](http://x)\n```\ncode\n```"_s);
        QVERIFY(speech.contains(u"Title"_s) && speech.contains(u"link"_s));
        QVERIFY(!speech.contains(u'#') && !speech.contains(u'*') && !speech.contains(u"http"_s));
    }

    void crypto()
    {
        const QByteArray salt = crypto::randomBytes(crypto::kSaltBytes);
        const QByteArray key = crypto::argon2id("correct horse", salt, 1024, 2);
        QCOMPARE(key.size(), crypto::kKeyBytes);
        QCOMPARE(crypto::argon2id("correct horse", salt, 1024, 2), key);
        QVERIFY(crypto::argon2id("wrong horse", salt, 1024, 2) != key);

        const QByteArray sealed = crypto::seal(key, "snapshot", "profile-1");
        QCOMPARE(crypto::open(key, sealed, "profile-1").value_or(QByteArray{}), QByteArray("snapshot"));
        QVERIFY(!crypto::open(key, sealed, "profile-2"));
        QVERIFY(!crypto::open(crypto::randomBytes(32), sealed, "profile-1"));
        QByteArray tampered = sealed;
        tampered[tampered.size() - 1] = char(tampered.back() ^ 1);
        QVERIFY(!crypto::open(key, tampered, "profile-1"));
        // Two seals of the same text differ: the nonce is random.
        QVERIFY(crypto::seal(key, "snapshot", "profile-1") != sealed);
    }

    void wireFixtures()
    {
        const QJsonObject f = fixture("protocol_v1.json");
        QVERIFY(!f.isEmpty());
        const Message m = Message::fromJson(f["message"_L1].toObject());
        QCOMPARE(m.id, u"1024"_s);
        QCOMPARE(m.role, Message::Assistant);
        QCOMPARE(m.attachments.size(), 2);
        QVERIFY(m.attachments.at(0).image && !m.attachments.at(1).image);
        QCOMPARE(m.attachments.at(1).name, u"logs.zip"_s);
        QCOMPARE(m.tools.size(), 2);
        QCOMPARE(m.tools.at(1).error, u"exit 1"_s);
        QCOMPARE(m.tools.at(0).durationMs, 800);
        QCOMPARE(m.tokensOut, 340);
        QCOMPARE(m.reactions, QStringList{u"👍"_s});

        // The offline snapshot keeps a short note of each call, enough to
        // say what it was after a restart, and none of what it read or wrote.
        Message worked;
        worked.id = u"7"_s;
        worked.role = Message::Assistant;
        ToolCall build;
        build.id = u"t1"_s;
        build.name = u"Bash"_s;
        build.input = {{"command"_L1, u"cmake --build build"_s}, {"description"_L1, u"Build the app"_s}};
        build.output = u"a very long log that must not be kept"_s;
        build.error = u"exit 2\nninja: build stopped"_s;
        build.durationMs = 1200;
        build.done = true;
        worked.tools << build;
        const QJsonObject kept = worked.toSnapshot();
        const QByteArray keptText = QJsonDocument(kept).toJson();
        QVERIFY(!keptText.contains("very long log") && !keptText.contains("ninja"));
        const Message restored = Message::fromJson(kept);
        QCOMPARE(restored.tools.size(), 1);
        const QVariantMap row = restored.tools.first().toVariant();
        QCOMPARE(row.value(u"purpose"_s).toString(), u"Build the app"_s);
        QCOMPARE(row.value(u"detail"_s).toString(), u"cmake --build build"_s);
        QCOMPARE(row.value(u"kind"_s).toString(), u"command"_s);
        QCOMPARE(row.value(u"durationMs"_s).toLongLong(), 1200);
        QVERIFY(row.value(u"failed"_s).toBool());
        QCOMPARE(row.value(u"error"_s).toString(), u"exit 2"_s);

        const Chat c = Chat::fromJson(f["chat"_L1].toObject());
        QCOMPARE(c.title, u"Protocol design"_s);
        QCOMPARE(c.effort, u"high"_s);
        QVERIFY(c.pulse && !c.hasQueued && !c.contextKnown);

        // Tolerance: wrong types and missing fields never throw or misparse.
        const Message odd = Message::fromJson({{"id"_L1, 7}, {"text"_L1, QJsonValue()},
                                               {"tools"_L1, u"nope"_s}, {"future"_L1, true}});
        QCOMPARE(odd.id, u"7"_s);
        QVERIFY(odd.text.isEmpty() && odd.tools.isEmpty());
        QCOMPARE(Chat::fromJson({{"title"_L1, u"a &amp; b &lt;c&gt;"_s}}).title, u"a & b <c>"_s);
    }

    void messageOrdering()
    {
        const auto msg = [](const QString &id, qint64 ts) {
            Message m;
            m.id = id;
            m.ts = ts;
            return m;
        };
        QList<Message> rows{msg(u"sys-9"_s, 5), msg(u"12"_s, 5), msg(u"3"_s, 5), msg(u"99"_s, 1)};
        std::sort(rows.begin(), rows.end(), messageLess);
        QStringList order;
        for (const Message &m : rows)
            order << m.id;
        // By time, then numeric id (3 before 12), local notes last.
        QCOMPARE(order, (QStringList{u"99"_s, u"3"_s, u"12"_s, u"sys-9"_s}));
    }

    void toolDescriptions()
    {
        QVariantMap d = describeTool(u"mcp__search__web_search"_s, {{"query"_L1, u"qt sse"_s}});
        QCOMPARE(d.value(u"label"_s).toString(), u"Web search"_s);
        QCOMPARE(d.value(u"group"_s).toString(), u"search"_s);
        QCOMPARE(d.value(u"detail"_s).toString(), u"qt sse"_s);
        d = describeTool(u"Bash"_s, {{"command"_L1, u"ls   -la\n/tmp"_s}});
        QCOMPARE(d.value(u"detail"_s).toString(), u"ls -la /tmp"_s);
        // No stated reason is no reason: the command is never passed off as one.
        QCOMPARE(d.value(u"purpose"_s).toString(), QString());
        d = describeTool(u"Bash"_s, {{"command"_L1, u"qmake --version"_s},
                                     {"description"_L1, u"Check which  Qt\nis installed"_s}});
        QCOMPARE(d.value(u"detail"_s).toString(), u"qmake --version"_s);
        QCOMPARE(d.value(u"purpose"_s).toString(), u"Check which Qt is installed"_s);
        QCOMPARE(d.value(u"kind"_s).toString(), u"command"_s);
        // A search is known by what it looked for, not by where.
        d = describeTool(u"Grep"_s, {{"path"_L1, u"src"_s}, {"pattern"_L1, u"reconnect"_s}});
        QCOMPARE(d.value(u"detail"_s).toString(), u"reconnect"_s);
    }

    void toolKindsAndSummary()
    {
        // The same work under each backend's spelling.
        QCOMPARE(toolKind(u"Bash"_s), u"command"_s);
        QCOMPARE(toolKind(u"run_terminal_cmd"_s), u"command"_s);
        QCOMPARE(toolKind(u"Read"_s), u"read"_s);
        QCOMPARE(toolKind(u"mcp__fs__read_file"_s), u"read"_s);
        QCOMPARE(toolKind(u"MultiEdit"_s), u"edit"_s);
        QCOMPARE(toolKind(u"apply_patch"_s), u"edit"_s);
        QCOMPARE(toolKind(u"Grep"_s), u"search"_s);
        QCOMPARE(toolKind(u"WebFetch"_s), u"web"_s);
        QCOMPARE(toolKind(u"Task"_s), u"agent"_s);
        QCOMPARE(toolKind(u"mcp__email-tools__search_emails"_s), u"other"_s);

        const auto call = [](const QString &name, const QJsonObject &input, qint64 ms,
                             bool done = true, const QString &error = {}) {
            ToolCall t;
            t.name = name;
            t.input = input;
            t.durationMs = ms;
            t.done = done;
            t.error = error;
            return QVariant(t.toVariant());
        };
        const QVariantList tools{
            call(u"Bash"_s, {{"command"_L1, u"ls"_s}, {"description"_L1, u"List the build"_s}}, 300),
            call(u"Read"_s, {{"file_path"_L1, u"a.cpp"_s}}, 40),
            call(u"Bash"_s, {{"command"_L1, u"make"_s}, {"description"_L1, u"Build it"_s}}, 1200,
                 true, u"exit 2"_s),
            call(u"Bash"_s, {{"command"_L1, u"ls"_s}, {"description"_L1, u"List the build"_s}}, 60),
            call(u"mcp__mail__send"_s, {}, -1, false),
        };
        const QVariantMap sum = summariseTools(tools);
        QCOMPARE(sum.value(u"total"_s).toInt(), 5);
        QCOMPARE(sum.value(u"finished"_s).toInt(), 4);
        QCOMPARE(sum.value(u"failed"_s).toInt(), 1);
        // In the order the work happened, each kind once.
        const QVariantList kinds = sum.value(u"kinds"_s).toList();
        QCOMPARE(kinds.size(), 3);
        QCOMPARE(kinds.at(0).toMap().value(u"kind"_s).toString(), u"command"_s);
        QCOMPARE(kinds.at(0).toMap().value(u"count"_s).toInt(), 3);
        QCOMPARE(kinds.at(1).toMap().value(u"kind"_s).toString(), u"read"_s);
        QCOMPARE(kinds.at(2).toMap().value(u"kind"_s).toString(), u"other"_s);
        QCOMPARE(kinds.at(2).toMap().value(u"label"_s).toString(), u"Send"_s);
        // The call still in flight is the one to name; an unknown duration adds nothing.
        QCOMPARE(sum.value(u"running"_s).toMap().value(u"name"_s).toString(), u"mcp__mail__send"_s);
        QCOMPARE(sum.value(u"duration"_s).toString(), formatDuration(1600));
        // Nothing running once everything has answered, and nothing at all for nothing.
        QVERIFY(summariseTools(tools.mid(0, 4)).value(u"running"_s).toMap().isEmpty());
        QCOMPARE(summariseTools({}).value(u"total"_s).toInt(), 0);
    }

    void chatListOrderAndFilter()
    {
        ChatListModel model;
        ChatFilterModel filter;
        filter.setSourceModel(&model);
        const auto chat = [](const QString &id, const QString &title, qint64 at) {
            Chat c;
            c.id = id;
            c.title = title;
            c.lastActive = at;
            return c;
        };
        model.setChats({chat(u"a"_s, u"Alpha"_s, 10), chat(u"b"_s, u"Beta"_s, 30),
                        chat(u"c"_s, u"Gamma"_s, 20)});
        const auto order = [&] {
            QStringList ids;
            for (const Chat &c : model.chats())
                ids << c.id;
            return ids.join(u',');
        };
        QCOMPARE(order(), u"b,c,a"_s);
        model.upsert(chat(u"a"_s, u"Alpha"_s, 40)); // activity moves it to the top
        QCOMPARE(order(), u"a,b,c"_s);
        model.upsert(chat(u"d"_s, u"Delta"_s, 25)); // new, lands in the middle
        QCOMPARE(order(), u"a,b,d,c"_s);
        model.upsert(chat(u"a"_s, u"Alpha"_s, 5)); // and back to the bottom
        QCOMPARE(order(), u"b,d,c,a"_s);

        filter.setFilter(u"ta"_s);
        QCOMPARE(filter.rowCount(), 2); // Beta, Delta
        filter.setFilter({});
        QCOMPARE(filter.rowCount(), 4);
        QCOMPARE(ChatListModel::sectionFor(QDateTime::currentMSecsSinceEpoch()), u"Today"_s);
    }

    void heartbeatBackoff()
    {
        QCOMPARE(MeshService::heartbeatDelayMs(0), 60'000);
        QCOMPARE(MeshService::heartbeatDelayMs(1), 30'000);
        QCOMPARE(MeshService::heartbeatDelayMs(2), 60'000);
        QCOMPARE(MeshService::heartbeatDelayMs(4), 240'000);
        QCOMPARE(MeshService::heartbeatDelayMs(5), 300'000);
        QCOMPARE(MeshService::heartbeatDelayMs(500), 300'000);
    }

    void meshCapabilitiesMatchProtocol()
    {
        const QJsonObject f = fixture("mesh_v1.json");
        QStringList core, control;
        for (const auto &v : f["companionCoreCapabilities"_L1].toArray())
            core << v.toString();
        for (const auto &v : f["companionDeviceControlCapabilities"_L1].toArray())
            control << v.toString();
        QCOMPARE(MeshService::capabilitiesFor(false), core);
        // install_apk is Android package installation at an elevated tier,
        // which this client does not implement and so must not advertise.
        control.removeAll(u"install_apk"_s);
        QCOMPARE(MeshService::capabilitiesFor(true), core + control);
    }

    void deviceExecFixtureCommands()
    {
        QTemporaryDir tmp;
        const QJsonObject f = fixture("mesh_v1.json");
        const QJsonObject files = f["sandboxFiles"_L1].toObject();
        for (auto it = files.begin(); it != files.end(); ++it) {
            QFile out(tmp.filePath(it.key()));
            QVERIFY(out.open(QIODevice::WriteOnly));
            out.write(it.value().toString().toUtf8());
        }
        DeviceExec exec;
        int ran = 0;
        for (const auto &v : f["commands"_L1].toArray()) {
            const QJsonObject entry = v.toObject();
            if (!entry["run"_L1].toBool())
                continue;
            const QJsonObject cmd = entry["command"_L1].toObject();
            const QString name = cmd["name"_L1].toString();
            if (name == "ring"_L1 || name == "status"_L1)
                continue; // answered by the mesh service, not the executor
            const QByteArray raw = QJsonDocument(cmd["params"_L1].toObject()).toJson();
            const QJsonObject params = QJsonDocument::fromJson(
                QByteArray(raw).replace("{{TMP}}", tmp.path().toUtf8())).object();
            bool answered = false;
            CommandOutcome outcome;
            QVERIFY2(exec.handle(name, params, [&](const CommandOutcome &o) {
                outcome = o;
                answered = true;
            }), qPrintable(name));
            QTRY_VERIFY_WITH_TIMEOUT(answered, 10'000);
            QVERIFY2(outcome.ok == entry["expectOk"_L1].toBool(),
                     qPrintable(name + u": "_s + outcome.message));
            // The daemon's tools read exactly these keys.
            for (const auto &key : entry["dataKeys"_L1].toArray())
                QVERIFY2(outcome.data.contains(key.toString()),
                         qPrintable(name + u" lacks "_s + key.toString()));
            ++ran;
        }
        QCOMPARE(ran, 8);
        QVERIFY(QFile::exists(tmp.filePath(u"write.txt"_s)));
        QVERIFY(!QFile::exists(tmp.filePath(u"delete-me.txt"_s)));
        QVERIFY(QFile::exists(tmp.filePath(u"move-dst.txt"_s)));
        QVERIFY(QDir(tmp.filePath(u"newdir"_s)).exists());
    }

    void deviceExecEdges()
    {
        QTemporaryDir tmp;
        DeviceExec exec;
        // Chunks must be appended in order.
        const QString path = tmp.filePath(u"chunks.bin"_s);
        QVERIFY(exec.writeFile(path, "abc", 0, true).ok);
        QVERIFY(exec.writeFile(path, "def", 3, false).ok);
        QVERIFY(!exec.writeFile(path, "zzz", 3, false).ok);
        const CommandOutcome read = exec.readFile(path, 2, 2);
        QCOMPARE(QByteArray::fromBase64(read.data["base64"_L1].toString().toLatin1()),
                 QByteArray("cd"));
        QVERIFY(!read.data["eof"_L1].toBool());
        QVERIFY(exec.readFile(path, 4, 100).data["eof"_L1].toBool());

        exec.writeLimit = [] { return qint64(4); };
        QVERIFY(!exec.writeFile(tmp.filePath(u"big"_s), "12345", 0, true).ok);

        // A failing command still carries its output and exit code back.
        CommandOutcome o;
        bool done = false;
#if defined(Q_OS_WIN)
        exec.exec(u"echo out & echo err 1>&2 & exit 3"_s, tmp.path(), 5000,
                  [&](const CommandOutcome &r) { o = r; done = true; });
#else
        exec.exec(u"echo out; echo err 1>&2; exit 3"_s, tmp.path(), 5000,
                  [&](const CommandOutcome &r) { o = r; done = true; });
#endif
        QTRY_VERIFY_WITH_TIMEOUT(done, 10'000);
        QVERIFY(!o.ok);
        QCOMPARE(o.data["exitCode"_L1].toInt(), 3);
        QCOMPARE(o.data["stdout"_L1].toString().trimmed(), u"out"_s);
        QCOMPARE(o.data["stderr"_L1].toString().trimmed(), u"err"_s);

        done = false;
#if defined(Q_OS_WIN)
        exec.exec(u"ping -n 30 127.0.0.1 >nul"_s, {}, 1000, [&](const CommandOutcome &r) { o = r; done = true; });
#else
        exec.exec(u"sleep 30"_s, {}, 1000, [&](const CommandOutcome &r) { o = r; done = true; });
#endif
        QTRY_VERIFY_WITH_TIMEOUT(done, 10'000);
        QVERIFY(!o.ok);
        QVERIFY(o.data["stderr"_L1].toString().contains(u"timeout"_s));
    }

    void selfUpdateOnlyAcceptsTalosBuilds()
    {
        QTemporaryDir dir;
        const auto write = [&](const QString &name, const QByteArray &bytes) {
            QFile f(dir.filePath(name));
            [&] { QVERIFY(f.open(QIODevice::WriteOnly)); }();
            f.write(bytes);
            return dir.filePath(name);
        };
        const auto sha = [](const QString &path) {
            QFile f(path);
            if (!f.open(QIODevice::ReadOnly))
                return QString();
            return QString::fromLatin1(
                QCryptographicHash::hash(f.readAll(), QCryptographicHash::Sha256).toHex());
        };
        // The marker is assembled here so this test binary carries no
        // second complete one.
        const QByteArray marker = QByteArray("TALOS-BUILD-") + "VERSION:";
#if defined(Q_OS_WIN)
        const QString exe = write(u"talos.exe"_s, "old program " + marker + "1.0.0;");
        const QString newer = write(u"newer.exe"_s, QByteArray(3000, 'x') + marker + "1.2.0; tail");
        const QString older = write(u"older.exe"_s, marker + "0.9.0;");
        const QString node = write(u"talon-node.exe"_s, "a different program entirely");
#else
        const QString exe = write(u"talos"_s, "old program " + marker + "1.0.0;");
        const QString newer = write(u"newer"_s, QByteArray(3000, 'x') + marker + "1.2.0; tail");
        const QString older = write(u"older"_s, marker + "0.9.0;");
        const QString node = write(u"talon-node"_s, "a different program entirely");
#endif

        QCOMPARE(selfupdate::versionOf(newer), u"1.2.0"_s);
        QCOMPARE(selfupdate::versionOf(node), QString());
        // This test binary links the core, so it is a Talos build itself.
        QCOMPARE(selfupdate::versionOf(QCoreApplication::applicationFilePath()),
                 QStringLiteral(TALOS_VERSION));

        QString error;
        selfupdate::Request req{newer, u"00"_s.repeated(32), u"1.0.0"_s, false};
        QVERIFY(selfupdate::install(exe, req, &error).isEmpty());
        QVERIFY(error.contains(u"integrity"_s));
        QCOMPARE(selfupdate::versionOf(exe), u"1.0.0"_s); // untouched

        req = {node, sha(node), u"1.0.0"_s, false};
        QVERIFY(selfupdate::install(exe, req, &error).isEmpty());
        QVERIFY(error.contains(u"not a Talos build"_s));

        req = {older, sha(older), u"1.0.0"_s, false};
        QVERIFY(selfupdate::install(exe, req, &error).isEmpty());
        QVERIFY(error.contains(u"downgrade"_s));
        QVERIFY(!QFile::exists(dir.filePath(u".talos-update"_s))); // nothing left staged

        req = {newer, sha(newer), u"1.0.0"_s, false};
        QCOMPARE(selfupdate::install(exe, req, &error), u"1.2.0"_s);
        QCOMPARE(selfupdate::versionOf(exe), u"1.2.0"_s);
        QVERIFY(QFileInfo(exe).isExecutable());

        req = {older, sha(older), u"1.2.0"_s, true};
        QCOMPARE(selfupdate::install(exe, req, &error), u"0.9.0"_s);

        QCOMPARE(selfupdate::compareVersions(u"v1.2.0"_s, u"1.10.0"_s), -1);
        QCOMPARE(selfupdate::compareVersions(u"2.0.0-rc1"_s, u"2.0.0"_s), -1);
        QCOMPARE(selfupdate::compareVersions(u"talos-v1.0"_s, u"1.0.0"_s), 0);
    }

    void releaseReplacesTheProgramWhole()
    {
        QTemporaryDir dir;
        const auto write = [&](const QString &name, const QByteArray &bytes) {
            QFile f(dir.filePath(name));
            [&] { QVERIFY(f.open(QIODevice::WriteOnly)); }();
            f.write(bytes);
            return dir.filePath(name);
        };
        const auto read = [](const QString &path) {
            QFile f(path);
            return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
        };
#if !defined(Q_OS_WIN)
        const QString exe = write(u"Talos.AppImage"_s, "the old build");
        const QString fresh = write(u"download"_s, QByteArray(70000, 'n'));
        QString error;
        QVERIFY(selfupdate::replaceFile(exe, fresh, &error));
        QCOMPARE(read(exe), QByteArray(70000, 'n'));
        QVERIFY(QFileInfo(exe).isExecutable());
        QVERIFY(QFile::exists(fresh)); // the download is the caller's to clear
        QVERIFY(!QFile::exists(dir.filePath(u".talos-update"_s)));

        QVERIFY(!selfupdate::replaceFile(exe, dir.filePath(u"missing"_s), &error));
        QVERIFY(!error.isEmpty());
        QCOMPARE(read(exe), QByteArray(70000, 'n')); // untouched
#endif
        // Nothing on offer, nothing to do with it.
        QCOMPARE(selfupdate::releaseMode(QString()), QString());
        QCOMPARE(selfupdate::releaseMode(u"notes.txt"_s), QString());
        const selfupdate::Applied a = selfupdate::applyRelease(dir.filePath(u"notes.txt"_s),
                                                               u"9.9.9"_s);
        QVERIFY(!a.ok);
        QVERIFY(!a.error.isEmpty());
    }

    void silentInstallScripts()
    {
        // Paths go to a shell: whatever they contain stays one word.
        const QString digest = u"ab"_s.repeated(32);
        const QString stage = MeshService::stageApkScript(u"/sdcard/it's here/a b.apk"_s, digest);
        QVERIFY(stage.contains(u"[ -f '/sdcard/it'\\''s here/a b.apk' ] || exit 3"_s));
        QVERIFY(stage.contains(u"mktemp -d -p '/data/local/tmp' talos-update."_s));
        QVERIFY(stage.contains(u"!= '%1' ]"_s.arg(digest)));
        QVERIFY(stage.endsWith(u"echo \"$d\""_s));

        const QString dir = u"/data/local/tmp/talos-update.Ab12"_s;
        const QString keep = MeshService::installApkWorker(dir, digest, 3, false);
        QVERIFY(keep.startsWith(u"sleep 3; "_s));
        QVERIFY(keep.contains(u"pm install -r '%1/update.apk' > '%1/install.log'"_s.arg(dir)));
        QVERIFY(!keep.contains(u" -d "_s));
        QVERIFY(keep.contains(u"= '%1' ]"_s.arg(digest)));
        QVERIFY(keep.endsWith(u"rm -f '%1/update.apk'"_s.arg(dir)));
        QVERIFY(MeshService::installApkWorker(dir, QString(), 0, true)
                    .contains(u"pm install -r -d "_s));
        // Opened again only when the install went through.
        QVERIFY(MeshService::installApkWorker(dir, digest, 1, false, u"dev.talos.client/.Main"_s)
                    .contains(u"install.log' 2>&1 && am start -n 'dev.talos.client/.Main' >> "_s));
#if defined(Q_OS_UNIX)
        // The staging script's own logic, run here against a folder of ours.
        QTemporaryDir tmp;
        QFile apk(tmp.filePath(u"it's an.apk"_s));
        QVERIFY(apk.open(QIODevice::WriteOnly));
        apk.write("not really an apk");
        apk.close();
        QString script = MeshService::stageApkScript(apk.fileName(), QString());
        script.replace(u"-p '/data/local/tmp' talos-update.XXXXXXXXXX"_s,
                       u"'%1/talos-update.XXXXXXXXXX'"_s.arg(tmp.path()));
        QProcess sh;
        sh.start(u"/bin/sh"_s, {u"-c"_s, script});
        QVERIFY(sh.waitForFinished(10'000));
        QCOMPARE(sh.exitCode(), 0);
        const QString staged = QString::fromUtf8(sh.readAllStandardOutput()).trimmed();
        QVERIFY(staged.startsWith(tmp.path() + u"/talos-update."_s));
        QVERIFY(QFile::exists(staged + u"/update.apk"_s));
        // The same from the script's input, for a file the shell cannot read.
        script = MeshService::stageApkScript(QString(), QString());
        script.replace(u"-p '/data/local/tmp' talos-update.XXXXXXXXXX"_s,
                       u"'%1/talos-update.XXXXXXXXXX'"_s.arg(tmp.path()));
        sh.setStandardInputFile(apk.fileName());
        sh.start(u"/bin/sh"_s, {u"-c"_s, script});
        QVERIFY(sh.waitForFinished(10'000));
        QCOMPARE(sh.exitCode(), 0);
        QFile fed(QString::fromUtf8(sh.readAllStandardOutput()).trimmed() + u"/update.apk"_s);
        QVERIFY(fed.open(QIODevice::ReadOnly));
        QCOMPARE(fed.readAll(), QByteArray("not really an apk"));
        sh.setStandardInputFile(QProcess::nullDevice());
        sh.start(u"/bin/sh"_s, {u"-c"_s, MeshService::stageApkScript(tmp.filePath(u"none"_s), {})});
        QVERIFY(sh.waitForFinished(10'000));
        QCOMPARE(sh.exitCode(), 3);
#endif
    }

    void serviceUnit()
    {
        const QString unit = service::unitText(u"/opt/My Apps/talos 100%"_s);
        // A path with spaces stays one argument, and % is not a specifier.
        QVERIFY(unit.contains(u"ExecStart=\"/opt/My Apps/talos 100%%\" --headless\n"_s));
        QVERIFY(unit.contains(u"Restart=always"_s));
        QVERIFY(unit.contains(u"WantedBy=default.target"_s));
    }

    void launchAgent()
    {
        // What the Mac's background service is installed as. A path with an
        // ampersand or a quote must stay one argument of a valid plist.
        const QString agent = service::agentText(u"/Applications/A&B \"x\"/Talos.app/Contents/MacOS/Talos"_s,
                                                 {}, {});
        QVERIFY(agent.contains(u"<string>/Applications/A&amp;B &quot;x&quot;/Talos.app/Contents/MacOS/Talos"
                               "</string><string>--headless</string>"_s));
        QVERIFY(agent.contains(u"<key>KeepAlive</key><true/>"_s));
        QVERIFY(agent.contains(u"<key>RunAtLoad</key><true/>"_s));
        QVERIFY(!agent.contains(u"TALOS_HOME"_s));
        QVERIFY(!agent.contains(u"StandardErrorPath"_s));
        // A scratch profile's service serves that profile and says where it logs.
        const QString scratch = service::agentText(u"/t/Talos"_s, u"/tmp/a <b>"_s, u"/tmp/mesh.log"_s);
        QVERIFY(scratch.contains(u"<key>TALOS_HOME</key><string>/tmp/a &lt;b&gt;</string>"_s));
        QVERIFY(scratch.contains(u"<key>StandardErrorPath</key><string>/tmp/mesh.log</string>"_s));
#if defined(Q_OS_MACOS)
        // And the system's own reader agrees it is a property list.
        QTemporaryDir dir;
        QFile file(dir.filePath(u"agent.plist"_s));
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write(scratch.toUtf8());
        file.close();
        QCOMPARE(QProcess::execute(u"/usr/bin/plutil"_s, {u"-lint"_s, u"-s"_s, file.fileName()}), 0);
        QVERIFY(service::unitPath().endsWith(u"/Library/LaunchAgents/dev.talos.client.mesh.plist"_s));
        QVERIFY(service::supported());
#endif
    }

    void macKeyCodes()
    {
        // Named keys and modifiers are positions on a Mac keyboard…
        QCOMPARE(ScreenControl::macKeyCode(ScreenControl::keysymFor(u"escape"_s)), 53);
        QCOMPARE(ScreenControl::macKeyCode(ScreenControl::keysymFor(u"return"_s)), 36);
        QCOMPARE(ScreenControl::macKeyCode(ScreenControl::keysymFor(u"left"_s)), 123);
        QCOMPARE(ScreenControl::macKeyCode(ScreenControl::keysymFor(u"f1"_s)), 122);
        QCOMPARE(ScreenControl::macKeyCode(ScreenControl::keysymFor(u"f12"_s)), 111);
        QCOMPARE(ScreenControl::macKeyCode(ScreenControl::keysymFor(u"space"_s)), 49);
        QList<int> mods;
        int key = 0;
        QString error;
        QVERIFY(ScreenControl::parseCombo(u"cmd+shift+z"_s, &mods, &key, &error));
        QCOMPARE(ScreenControl::macKeyCode(mods.at(0)), 55); // Command
        QCOMPARE(ScreenControl::macKeyCode(mods.at(1)), 56); // Shift
        // …while a character is typed as itself, whatever the layout.
        QCOMPARE(ScreenControl::macKeyCode(key), -1);
        QCOMPARE(ScreenControl::macKeyCode(ScreenControl::keysymFor(u"€"_s)), -1);
        QCOMPARE(ScreenControl::macKeyCode(0xffbe + 24), -1); // past F20
    }

    void bootDaemonPlist()
    {
        // Ported from talon PR 1374: the daemon runs as the account, never
        // root, with that account's HOME, and every value is XML-escaped.
        const QString text = service::daemonText(u"/Applications/A&B.app/Contents/MacOS/talos"_s,
                                                 u"dylan"_s, u"/Users/dylan"_s,
                                                 u"/tmp/<scratch>"_s, u"/Users/dylan/Library/Logs/Talos/mesh.log"_s);
        QVERIFY(text.contains(u"<key>UserName</key><string>dylan</string>"_s));
        QVERIFY(text.contains(u"<key>HOME</key><string>/Users/dylan</string>"_s));
        QVERIFY(text.contains(u"<string>/Applications/A&amp;B.app/Contents/MacOS/talos</string>"_s));
        QVERIFY(text.contains(u"<key>TALOS_HOME</key><string>/tmp/&lt;scratch&gt;</string>"_s));
        QVERIFY(text.contains(u"<string>--headless</string>"_s));
        QVERIFY(!text.contains(u"root"_s));
        // Well-formed: it parses as XML.
        QXmlStreamReader xml(text);
        while (!xml.atEnd())
            xml.readNext();
        QVERIFY2(!xml.hasError(), qPrintable(xml.errorString()));
#if !defined(Q_OS_MACOS)
        QVERIFY(!service::atBoot());
        QString error;
        QVERIFY(!service::installAtBoot(&error));
        QVERIFY(!error.isEmpty());
#endif
    }

    void hostTelemetryFormat()
    {
        // The node's own wording, so a status reads the same from either.
        QCOMPARE(platform::formatBytes(0), u"0 B"_s);
        QCOMPARE(platform::formatBytes(1023), u"1023 B"_s);
        QCOMPARE(platform::formatBytes(1024), u"1.0 KB"_s);
        QCOMPARE(platform::formatBytes(quint64(3.5 * 1024 * 1024 * 1024)), u"3.5 GB"_s);
        QCOMPARE(platform::formatUptime(12), u"12s"_s);
        QCOMPARE(platform::formatUptime(240), u"4m0s"_s);
        QCOMPARE(platform::formatUptime(93784), u"26h3m4s"_s);
        QCOMPARE(platform::formatUptime(-5), u"0s"_s);
        QCOMPARE(platform::formatFreeOf(1024, 2048), u"1.0 KB free of 2.0 KB"_s);
        QCOMPARE(platform::formatFreeOf(1024, 2048, u"C:"_s), u"1.0 KB free of 2.0 KB on C:"_s);
        QVERIFY(platform::formatFreeOf(1, 0).isEmpty());
        QVERIFY(platform::formatFreeOf(3, 2).isEmpty());
    }

    void hostTelemetry()
    {
#if defined(Q_OS_ANDROID) || defined(Q_OS_IOS)
        QSKIP("desktops only");
#else
        const QVariantMap info = platform::systemInfo();
        QVERIFY2(info.value(u"uptime"_s).toString().endsWith(u's'), qPrintable(info.value(u"uptime"_s).toString()));
        QVERIFY2(info.value(u"memory"_s).toString().contains(u" free of "_s), qPrintable(info.value(u"memory"_s).toString()));
        QVERIFY2(info.value(u"disk"_s).toString().contains(u" free of "_s), qPrintable(info.value(u"disk"_s).toString()));
#  if defined(Q_OS_WIN)
        QVERIFY(!info.contains(u"load"_s)); // Windows has no load average
#  else
        QCOMPARE(info.value(u"load"_s).toString().split(u' ').size(), 3);
#  endif
#endif
    }

    void thisMac()
    {
#if !defined(Q_OS_MACOS)
        QSKIP("the Mac's own facts");
#else
        QCOMPARE(platform::name(), u"macos"_s);
        QVERIFY(!platform::isMobile());
        // The name from Sharing, never the network name.
        const QString name = platform::deviceName();
        QVERIFY(!name.isEmpty());
        QVERIFY2(!name.endsWith(u".local"_s), qPrintable(name));
        // A model identifier such as "Mac16,1".
        QVERIFY(platform::systemInfo().value(u"hardware"_s).toString().contains(u','));
        // A desktop Mac has no battery, and says so the way Linux does;
        // a laptop reports both figures or neither.
        const platform::Battery battery = platform::battery();
        QVERIFY(battery.percent >= -1 && battery.percent <= 100);
        QCOMPARE(battery.percent < 0, battery.charging < 0);
        // The Keychain round trip, under a name nothing else uses.
        SecretStore &secrets = SecretStore::instance();
        const bool wasFileOnly = secrets.fileOnly();
        secrets.setFileOnly(false);
        const QString key = u"selftest/%1"_s.arg(QCoreApplication::applicationPid());
        bool found = true;
        secrets.read(key, &found);
        QVERIFY(!found);
        if (!secrets.write(key, "first")) {
            secrets.setFileOnly(wasFileOnly);
            QSKIP("no Keychain to write to in this session");
        }
        QCOMPARE(secrets.backendName(), u"the macOS Keychain"_s);
        QVERIFY(secrets.write(key, QByteArray("second\0value", 12)));
        QCOMPARE(secrets.read(key, &found), QByteArray("second\0value", 12));
        QVERIFY(found);
        secrets.remove(key);
        secrets.read(key, &found);
        QVERIFY(!found);
        secrets.setFileOnly(wasFileOnly);
#endif
    }

    void screenControlGeometryAndKeys()
    {
        double f = 0;
        QCOMPARE(ScreenControl::spaceFor({2560, 1440}, 1280, &f), QSize(1280, 720));
        QCOMPARE(f, 2.0);
        QCOMPARE(ScreenControl::spaceFor({1024, 768}, 1280, &f), QSize(1024, 768));
        QCOMPARE(f, 1.0);
        QCOMPARE(ScreenControl::spaceFor({1080, 1920}, 0, &f), QSize(720, 1280)); // portrait

        QCOMPARE(ScreenControl::keysymFor(u"Escape"_s), 0xff1b);
        QCOMPARE(ScreenControl::keysymFor(u"f5"_s), 0xffc2);
        QCOMPARE(ScreenControl::keysymFor(u"a"_s), int('a'));
        QCOMPARE(ScreenControl::keysymFor(u"€"_s), 0x010020ac);
        QCOMPARE(ScreenControl::keysymFor(u"nonsense"_s), 0);

        QList<int> mods;
        int key = 0;
        QString error;
        QVERIFY(ScreenControl::parseCombo(u"ctrl+shift+s"_s, &mods, &key, &error));
        QCOMPARE(mods, (QList<int>{0xffe3, 0xffe1}));
        QCOMPARE(key, int('s'));
        mods.clear();
        QVERIFY(ScreenControl::parseCombo(u"cmd++"_s, &mods, &key, &error));
        QCOMPARE(mods, QList<int>{0xffeb});
        QCOMPARE(key, int('+'));
        mods.clear();
        QVERIFY(ScreenControl::parseCombo(u"escape"_s, &mods, &key, &error));
        QVERIFY(mods.isEmpty());
        QVERIFY(!ScreenControl::parseCombo(u"hyper+x"_s, &mods, &key, &error));
        QVERIFY(!ScreenControl::parseCombo(u"  "_s, &mods, &key, &error));

        // A noisy image is squeezed under the byte budget by lowering the
        // quality first and the size only after that.
        QImage noise(1280, 720, QImage::Format_RGB888);
        for (int y = 0; y < noise.height(); ++y) {
            uchar *line = noise.scanLine(y);
            for (int x = 0; x < noise.width() * 3; ++x)
                line[x] = uchar((x * 131 + y * 71 + (x ^ y) * 13) & 0xff);
        }
        QSize size;
        int quality = 0;
        const QByteArray jpeg = ScreenControl::fitJpeg(noise, 70, 64 * 1024, &size, &quality, &error);
        QVERIFY2(!jpeg.isEmpty(), qPrintable(error));
        QVERIFY(jpeg.size() <= 64 * 1024);
        QVERIFY(quality <= 70);
        QVERIFY(size.width() <= 1280 && size.width() >= 320);
    }

    void storeRoundTrip()
    {
        QTemporaryDir tmp;
        QString id;
        {
            Store store(tmp.path());
            QVERIFY(!store.hasProfile());
            Profile p = Profile::defaults();
            p.local = false;
            p.host = u"talon.example.com"_s;
            p.tls = true;
            p.port = 443;
            p.token = u"s3cret-token"_s;
            p.clientP12 = "p12-bytes";
            p.clientP12Password = u"pw"_s;
            store.saveProfile(p, true);
            id = store.activeProfileId();
            store.setPref(u"theme"_s, u"dark"_s);
            store.setLastRead(u"chat"_s, 42);
            store.writeSnapshot(id, "{\"chats\":[]}");
        }
        // The profile file never holds the credentials.
        QFile profiles(tmp.filePath(u"config/profiles.json"_s));
        QVERIFY(profiles.open(QIODevice::ReadOnly));
        const QByteArray raw = profiles.readAll();
        QVERIFY(!raw.contains("s3cret-token") && !raw.contains("p12-bytes"));
#if !defined(Q_OS_WIN)
        QCOMPARE(QFile::permissions(tmp.filePath(u"config/secrets.json"_s))
                     & (QFile::ReadGroup | QFile::ReadOther), QFile::Permissions());
#endif

        Store store(tmp.path());
        QVERIFY(store.hasProfile());
        QCOMPARE(store.activeProfileMeta().token, QString());
        const Profile back = store.activeProfile();
        QCOMPARE(back.token, u"s3cret-token"_s);
        QCOMPARE(back.clientP12, QByteArray("p12-bytes"));
        QCOMPARE(store.prefString(u"theme"_s), u"dark"_s);
        QCOMPARE(store.lastRead(u"chat"_s), 42);
        QCOMPARE(store.readSnapshot(id), QByteArray("{\"chats\":[]}"));

        // With a lock configured the snapshot is sealed, and unreadable
        // without the key.
        const QByteArray key = crypto::randomBytes(32);
        bool unlocked = true;
        store.snapshotMustSeal = [] { return true; };
        store.snapshotKey = [&] { return unlocked ? key : QByteArray(); };
        store.writeSnapshot(id, "{\"secret\":1}");
        QVERIFY(!QFile::exists(tmp.filePath(u"data/snapshot-%1.json"_s.arg(id))));
        QFile sealed(tmp.filePath(u"data/snapshot-%1.sealed"_s.arg(id)));
        QVERIFY(sealed.open(QIODevice::ReadOnly));
        QVERIFY(!sealed.readAll().contains("secret"));
        QCOMPARE(store.readSnapshot(id), QByteArray("{\"secret\":1}"));
        unlocked = false;
        QVERIFY(store.readSnapshot(id).isEmpty());

        store.removeProfile(id);
        QVERIFY(!store.hasProfile());
        bool found = true;
        SecretStore_readCheck(id, &found);
        QVERIFY(!found);
    }

    // ── Against a live mock bridge ──────────────────────────────────────────

    void sessionAgainstBridge()
    {
        QTemporaryDir home, mockDir;
        Mock mock;
        if (!mock.start({u"--token"_s, u"shared-token"_s}, mockDir.path()))
            QSKIP("node is not available");

        Store store(home.path());
        Session session(&store);
        QSignalSpy arrived(&session, &Session::messageArrived);
        session.applyProfile(mock.profile());
        QTRY_COMPARE_WITH_TIMEOUT(session.conn(), int(Session::Connected), 10'000);
        QTRY_COMPARE_WITH_TIMEOUT(session.chatCount(), 4, 5000);
        QCOMPARE(session.botName(), u"Talon"_s);
        QVERIFY(session.hasCapability(u"plugins-skills"_s));

        // Two panes: the most recent chat opens by itself and loads.
        QCOMPARE(session.selectedChatId(), u"d_welcome"_s);
        QTRY_COMPARE_WITH_TIMEOUT(session.messages()->count(), 4, 5000);
        QTRY_VERIFY_WITH_TIMEOUT(!session.commands().isEmpty(), 5000);
        QTRY_VERIFY_WITH_TIMEOUT(!session.models().isEmpty(), 5000);
        QTRY_VERIFY_WITH_TIMEOUT(session.devices().size() >= 2, 5000);

        // The shared token is traded for this device's own credential, and
        // the profile on disk holds the new one.
        QTRY_VERIFY_WITH_TIMEOUT(isDeviceCredential(store.activeProfile().token), 5000);
        QVERIFY(isDeviceCredential(session.client()->endpoint().token));
        QCOMPARE(mock.state()["credentialUpgrades"_L1].toArray().first().toObject()
                     ["deviceId"_L1].toString(), store.prefString(u"meshDeviceId"_s));

        // A whole turn: reasoning, a tool call, streamed text, the reply.
        const int before = session.messages()->count();
        session.send(u"hello there"_s, {}, {});
        QTRY_VERIFY_WITH_TIMEOUT(session.turn()->active(), 5000);
        QTRY_VERIFY_WITH_TIMEOUT(!session.turn()->reasoning().isEmpty(), 5000);
        QTRY_VERIFY_WITH_TIMEOUT(!session.turn()->active(), 15'000);
        QCOMPARE(session.messages()->count(), before + 2);
        const QModelIndex last = session.messages()->index(before + 1);
        QCOMPARE(last.data(MessageListModel::RoleRole).toString(), u"assistant"_s);
        QVERIFY(last.data(MessageListModel::TextRole).toString().contains(u"hello there"_s));
        const QVariantList tools = last.data(MessageListModel::ToolsRole).toList();
        QCOMPARE(tools.size(), 1);
        QVERIFY(tools.first().toMap().value(u"done"_s).toBool());
        QVERIFY(!last.data(MessageListModel::StatsRole).toString().isEmpty());
        // The stream state is gone once the reply has landed.
        QVERIFY(session.turn()->text().isEmpty() && session.turn()->tools().isEmpty());
        QCOMPARE(arrived.size(), 2);
        // A code block in the reply became its own block.
        bool sawCode = false;
        for (const QVariant &b : last.data(MessageListModel::BlocksRole).toList())
            sawCode |= b.toMap().value(u"type"_s).toString() == "code"_L1;
        QVERIFY(sawCode);

        // Edits, reactions and deletions from the daemon.
        const QString replyId = last.data(MessageListModel::IdRole).toString();
        mock.emitEvent({{"kind"_L1, u"message_edited"_s}, {"chatId"_L1, u"d_welcome"_s},
                        {"messageId"_L1, replyId}, {"text"_L1, u"edited"_s}});
        QTRY_COMPARE_WITH_TIMEOUT(session.messages()->index(before + 1)
                                      .data(MessageListModel::TextRole).toString(),
                                  u"edited"_s, 5000);
        mock.emitEvent({{"kind"_L1, u"reaction"_s}, {"chatId"_L1, u"d_welcome"_s},
                        {"messageId"_L1, replyId}, {"emoji"_L1, u"🎉"_s}});
        QTRY_COMPARE_WITH_TIMEOUT(session.messages()->index(before + 1)
                                      .data(MessageListModel::ReactionsRole).toStringList(),
                                  QStringList{u"🎉"_s}, 5000);
        mock.emitEvent({{"kind"_L1, u"message_deleted"_s}, {"chatId"_L1, u"d_welcome"_s},
                        {"messageId"_L1, replyId}});
        QTRY_COMPARE_WITH_TIMEOUT(session.messages()->count(), before + 1, 5000);

        // Forward compatibility: unknown kinds and extra fields are ignored.
        for (const auto &v : fixture("events_v1.json")["forwardCompat"_L1].toArray())
            mock.emitEvent(v.toObject());
        mock.emitEvent({{"kind"_L1, u"error"_s}, {"chatId"_L1, u"d_welcome"_s},
                        {"message"_L1, u"SDK error: transient"_s}});
        QTRY_COMPARE_WITH_TIMEOUT(session.messages()->count(), before + 2, 5000);
        QCOMPARE(session.messages()->index(before + 1).data(MessageListModel::RoleRole).toString(),
                 u"system"_s);
        // The same failure again does not stack a second note.
        mock.emitEvent({{"kind"_L1, u"error"_s}, {"chatId"_L1, u"d_welcome"_s},
                        {"message"_L1, u"SDK error: transient"_s}});
        QTest::qWait(300);
        QCOMPARE(session.messages()->count(), before + 2);
        QCOMPARE(session.conn(), int(Session::Connected));

        // Activity in another chat marks it unread; opening it clears that.
        const auto unread = [&](const QString &id) {
            for (int i = 0; i < session.chatList()->rowCount(); ++i) {
                const QModelIndex idx = session.chatList()->index(i);
                if (idx.data(ChatListModel::IdRole).toString() == id)
                    return idx.data(ChatListModel::UnreadRole).toBool();
            }
            return false;
        };
        QVERIFY(!unread(u"d_trip"_s));
        QJsonObject trip = mock.call(u"/chats"_s)["chats"_L1].toArray().at(1).toObject();
        QCOMPARE(trip["id"_L1].toString(), u"d_trip"_s);
        trip["lastActive"_L1] = QDateTime::currentMSecsSinceEpoch() + 1000;
        mock.emitEvent({{"kind"_L1, u"chat_updated"_s}, {"chat"_L1, trip}});
        QTRY_VERIFY_WITH_TIMEOUT(unread(u"d_trip"_s), 5000);
        session.selectChat(u"d_trip"_s);
        QVERIFY(!unread(u"d_trip"_s));
        QTRY_COMPARE_WITH_TIMEOUT(session.messages()->count(), 2, 5000);

        // New chat, then walking away from it untouched deletes it again.
        session.newChat();
        QTRY_COMPARE_WITH_TIMEOUT(session.chatCount(), 5, 5000);
        const QString fresh = session.selectedChatId();
        QVERIFY(fresh != u"d_trip"_s);
        session.selectChat(u"d_trip"_s);
        QTRY_COMPARE_WITH_TIMEOUT(session.chatCount(), 4, 5000);

        // The daemon restarts: it says so, the stream drops, and the client
        // is back within a moment rather than after a climbing backoff.
        mock.call(u"/control"_s, QJsonObject{{"action"_L1, u"restart"_s}});
        QTRY_VERIFY_WITH_TIMEOUT(session.conn() != int(Session::Connected), 5000);
        QTRY_COMPARE_WITH_TIMEOUT(session.conn(), int(Session::Connected), 8000);

        // A cold start paints from the snapshot before any connection.
        session.persist();
        Session offline(&store);
        QCOMPARE(offline.chatCount(), 4);
        QCOMPARE(offline.conn(), int(Session::Idle));
        QVERIFY(offline.messages()->count() > 0);
    }

    void staleSnapshotGivesWayToTheServer()
    {
        QTemporaryDir home, mockDir;
        Mock mock;
        if (!mock.start({}, mockDir.path()))
            QSKIP("node is not available");
        Store store(home.path());
        store.saveProfile(mock.profile(), true);
        // A snapshot from another life of this daemon: rows the server no
        // longer has, with ids higher than anything it will return, and one
        // whose id a future message will reuse.
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        const auto row = [&](const QString &id, const QString &text) {
            return QJsonObject{{"id"_L1, id}, {"chatId"_L1, u"d_welcome"_s},
                               {"role"_L1, u"assistant"_s}, {"text"_L1, text}, {"ts"_L1, now}};
        };
        store.writeSnapshot(store.activeProfileId(), QJsonDocument(QJsonObject{
            {"chats"_L1, QJsonArray{QJsonObject{{"id"_L1, u"d_welcome"_s},
                                                 {"title"_L1, u"Old title"_s},
                                                 {"lastActive"_L1, now}}}},
            {"messages"_L1, QJsonObject{{"d_welcome"_L1,
                 QJsonArray{row(u"1011"_s, u"ghost one"_s), row(u"9000"_s, u"ghost two"_s)}}}},
        }).toJson());

        Session session(&store);
        QCOMPARE(session.messages()->count(), 2); // painted from the snapshot
        session.start();
        QTRY_COMPARE_WITH_TIMEOUT(session.conn(), int(Session::Connected), 10'000);
        QTRY_COMPARE_WITH_TIMEOUT(session.messages()->count(), 4, 5000);
        const auto texts = [&] {
            QStringList out;
            for (int i = 0; i < session.messages()->count(); ++i)
                out << session.messages()->index(i).data(MessageListModel::TextRole).toString();
            return out.join(u'|');
        };
        QVERIFY(!texts().contains(u"ghost"_s));

        // The next real message takes id 1011. It must show, not be mistaken
        // for the ghost that once had that id.
        session.send(u"are you there"_s, {}, {});
        QTRY_VERIFY_WITH_TIMEOUT(texts().contains(u"are you there"_s), 5000);
        QTRY_VERIFY_WITH_TIMEOUT(!session.turn()->active() && session.messages()->count() == 6,
                                 15'000);

        // A reset empties the chat here too, rather than keeping what was
        // on screen.
        session.resetChat(u"d_welcome"_s);
        QTRY_COMPARE_WITH_TIMEOUT(session.messages()->count(), 0, 5000);
        QTest::qWait(300);
        QCOMPARE(session.messages()->count(), 0);
    }

    void wrongTokenStopsRetrying()
    {
        QTemporaryDir home, mockDir;
        Mock mock;
        if (!mock.start({u"--token"_s, u"right"_s}, mockDir.path()))
            QSKIP("node is not available");
        Store store(home.path());
        Session session(&store);
        Profile p = mock.profile();
        p.token = u"wrong"_s;
        session.applyProfile(p);
        QTRY_COMPARE_WITH_TIMEOUT(session.conn(), int(Session::Error), 10'000);
        QVERIFY(session.connFatal());
        QVERIFY(session.connError().contains(u"Unauthorized"_s));
        // Fatal means stopped: no reconnect attempt sneaks in.
        QTest::qWait(1500);
        QCOMPARE(session.conn(), int(Session::Error));
    }

    void nothingListening()
    {
        QTemporaryDir home;
        Store store(home.path());
        Session session(&store);
        Profile p = Profile::defaults();
        p.local = false;
        p.host = u"127.0.0.1"_s;
        p.port = 1; // nothing listens here
        session.applyProfile(p);
        QTRY_COMPARE_WITH_TIMEOUT(session.conn(), int(Session::Error), 10'000);
        QVERIFY(!session.connFatal()); // this one heals by retrying
        QVERIFY(session.connError().contains(u"No Talon bridge"_s));
    }

    void localDiscovery()
    {
        QTemporaryDir home, mockDir, talonHome;
        Mock mock;
        if (!mock.start({u"--token"_s, u"local-token"_s, u"--discovery"_s,
                         talonHome.filePath(u"native-bridge.json"_s)}, mockDir.path()))
            QSKIP("node is not available");
        qputenv("TALON_HOME", talonHome.path().toUtf8());
        Store store(home.path());
        Session session(&store);
        // Nothing but "this computer": address and token come from the file.
        Profile p = Profile::defaults();
        p.local = true;
        session.applyProfile(p);
        QTRY_COMPARE_WITH_TIMEOUT(session.conn(), int(Session::Connected), 10'000);
        QCOMPARE(session.client()->endpoint().port, mock.info["port"_L1].toInt());
        // A same-machine client keeps the shared token by design.
        QTest::qWait(500);
        QVERIFY(mock.state()["credentialUpgrades"_L1].toArray().isEmpty());
        QVERIFY(store.activeProfile().token.isEmpty());
        qunsetenv("TALON_HOME");
    }

    void tlsPinning()
    {
        if (!haveOpenssl())
            QSKIP("openssl is not available");
        QTemporaryDir home, certsA, certsB;
        Mock mock;
        if (!mock.start({u"--tls"_s, u"--token"_s, u"tok"_s}, certsA.path()))
            QSKIP("node is not available");
        const QString fp = mock.info["fingerprint"_L1].toString();
        const int port = mock.info["port"_L1].toInt();

        // The probe reports the certificate without sending the token.
        QString probed;
        bool reached = false, probedDone = false;
        BridgeClient::probeCertificate(mock.profile(), this, [&](const QString &f, bool r) {
            probed = f;
            reached = r;
            probedDone = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(probedDone, 10'000);
        QVERIFY(reached);
        QCOMPARE(probed, fp);

        Store store(home.path());
        Session session(&store);
        session.applyProfile(mock.profile()); // no pin yet: first use adopts it
        QTRY_COMPARE_WITH_TIMEOUT(session.conn(), int(Session::Connected), 10'000);
        QCOMPARE(store.activeProfileMeta().fingerprint, fp);
        QVERIFY(store.activeProfileMeta().pinObserved);
        session.stop();

        // Same address, different certificate: refused, and it stays refused.
        mock.stop();
        Mock impostor;
        QVERIFY(impostor.start({u"--tls"_s, u"--token"_s, u"tok"_s, u"--port"_s,
                                QString::number(port)}, certsB.path()));
        QVERIFY(impostor.info["fingerprint"_L1].toString() != fp);
        session.start();
        QTRY_COMPARE_WITH_TIMEOUT(session.conn(), int(Session::Error), 10'000);
        QVERIFY(session.connFatal());
        QVERIFY(session.connError().contains(u"certificate"_s));
        // The impostor never saw the token.
        QVERIFY(impostor.state()["streams"_L1].toArray().isEmpty());
    }

    void commandsOnADaemonWithoutThem()
    {
        QTemporaryDir home, mockDir;
        Mock mock;
        if (!mock.start({u"--token"_s, u"tok"_s, u"--no-commands"_s}, mockDir.path()))
            QSKIP("node is not available");
        Store store(home.path());
        Session session(&store);
        QSignalSpy picker(&session, &Session::modelPickerRequested);
        session.applyProfile(mock.profile());
        QTRY_COMPARE_WITH_TIMEOUT(session.conn(), int(Session::Connected), 10'000);
        QVERIFY(!session.hasCapability(u"commands"_s));

        // The composer still has something to offer: the commands the app
        // can carry out through routes this daemon does have.
        QStringList names;
        for (const QVariant &c : session.commands())
            names << c.toMap().value(u"name"_s).toString();
        QCOMPARE(names, (QStringList{u"stop"_s, u"reset"_s, u"model"_s, u"effort"_s, u"pulse"_s}));

        QTRY_COMPARE_WITH_TIMEOUT(session.selectedChatId(), u"d_welcome"_s, 5000);
        const auto chat = [&] {
            for (const QJsonValue v : mock.state()["chats"_L1].toArray()) {
                if (v["id"_L1].toString() == "d_welcome"_L1)
                    return v.toObject();
            }
            return QJsonObject();
        };
        session.send(u"/pulse on"_s, {}, {});
        QTRY_VERIFY_WITH_TIMEOUT(chat()["pulse"_L1].toBool(), 5000);
        session.send(u"/effort high"_s, {}, {});
        QTRY_COMPARE_WITH_TIMEOUT(chat()["effort"_L1].toString(), u"high"_s, 5000);
        session.send(u"/model"_s, {}, {});
        QCOMPARE(picker.count(), 1);
        // None of that was sent to the model as a message...
        QVERIFY(mock.state()["sent"_L1].toArray().isEmpty());
        // ...and anything that isn't one of these still is.
        session.send(u"/etc/hosts looks odd"_s, {}, {});
        QTRY_COMPARE_WITH_TIMEOUT(mock.state()["sent"_L1].toArray().size(), 1, 5000);
    }

    void heartbeatModelFromTheComposer()
    {
        QTemporaryDir home, mockDir;
        Mock mock;
        if (!mock.start({u"--token"_s, u"tok"_s}, mockDir.path()))
            QSKIP("node is not available");
        Store store(home.path());
        Session session(&store);
        QJSEngine js;
        session.setScriptEngine(&js);
        QSignalSpy picker(&session, &Session::roleModelPickerRequested);
        session.applyProfile(mock.profile());
        QTRY_COMPARE_WITH_TIMEOUT(session.conn(), int(Session::Connected), 10'000);
        QTRY_COMPARE_WITH_TIMEOUT(session.selectedChatId(), u"d_welcome"_s, 5000);

        session.send(u"/model --role heartbeat"_s, {}, {});
        QCOMPARE(picker.count(), 1);
        QCOMPARE(picker.first().first().toString(), u"heartbeat"_s);
        session.send(u"/model --role=Heartbeat"_s, {}, {});
        QCOMPARE(picker.count(), 2);
        session.send(u"/model --role dream"_s, {}, {});
        QCOMPARE(picker.count(), 2);
        QVERIFY(mock.state()["sent"_L1].toArray().isEmpty());

        QJSValue cb = js.evaluate(u"(function (r) { got = r })"_s);
        session.fetchRoleModels(u"heartbeat"_s, cb);
        QTRY_VERIFY_WITH_TIMEOUT(js.globalObject().hasProperty(u"got"_s), 5000);
        const QVariantMap got = js.globalObject().property(u"got"_s).toVariant().toMap();
        QVERIFY(got.value(u"supported"_s).toBool());
        QCOMPARE(got.value(u"model"_s).toString(), QString());
        QCOMPARE(got.value(u"backend"_s).toString(), u"claude"_s);
        QVERIFY(!got.value(u"models"_s).toList().isEmpty());

        const QString pick = got.value(u"models"_s).toList().first().toMap().value(u"id"_s).toString();
        session.updateConfig({{u"heartbeatModel"_s, pick}}, {});
        QTRY_COMPARE_WITH_TIMEOUT(session.daemonConfig().value(u"heartbeatModel"_s).toString(), pick, 5000);
    }

    void signInFromTheComposer()
    {
        QTemporaryDir home, mockDir;
        Mock mock;
        if (!mock.start({u"--token"_s, u"tok"_s}, mockDir.path()))
            QSKIP("node is not available");
        Store store(home.path());
        Session session(&store);
        QJSEngine js;
        session.setScriptEngine(&js);
        QSignalSpy sheet(&session, &Session::loginSheetRequested);
        session.applyProfile(mock.profile());
        QTRY_COMPARE_WITH_TIMEOUT(session.conn(), int(Session::Connected), 10'000);
        QTRY_COMPARE_WITH_TIMEOUT(session.selectedChatId(), u"d_welcome"_s, 5000);
        QTRY_VERIFY_WITH_TIMEOUT(session.hasCapability(u"logins"_s), 5000);

        session.send(u"/auth"_s, {}, {});
        session.send(u"/AUTH "_s, {}, {});
        QCOMPARE(sheet.count(), 2);
        QVERIFY(mock.state()["sent"_L1].toArray().isEmpty());

        const auto call = [&js](auto run) {
            js.globalObject().deleteProperty(u"got"_s);
            run(js.evaluate(u"(function (r) { got = r })"_s));
            QTest::qWaitFor([&js] { return js.globalObject().hasProperty(u"got"_s); }, 5000);
            return js.globalObject().property(u"got"_s).toVariant().toMap();
        };
        const auto claude = [](const QVariantMap &r) {
            for (const QVariant &l : r.value(u"logins"_s).toList())
                if (l.toMap().value(u"provider"_s) == u"claude"_s)
                    return l.toMap();
            return QVariantMap();
        };

        QVERIFY(claude(call([&](QJSValue cb) { session.fetchLogins(cb); })).value(u"expired"_s).toBool());
        QVariantMap started = call([&](QJSValue cb) { session.startLogin(u"claude"_s, cb); });
        QVERIFY(started.value(u"ok"_s).toBool());
        QVERIFY(started.value(u"needsCode"_s).toBool());
        QVERIFY(started.value(u"url"_s).toString().startsWith(u"https://"_s));

        QVariantMap failed = call([&](QJSValue cb) { session.finishLogin(u"claude"_s, u"bad"_s, cb); });
        QVERIFY(!failed.value(u"ok"_s).toBool());
        QCOMPARE(failed.value(u"reason"_s).toString(), u"failed"_s);

        QVERIFY(call([&](QJSValue cb) { session.finishLogin(u"claude"_s, u"good#code"_s, cb); })
                    .value(u"ok"_s).toBool());
        QVERIFY(!claude(call([&](QJSValue cb) { session.fetchLogins(cb); })).value(u"expired"_s).toBool());
        QVERIFY(!call([&](QJSValue cb) { session.startLogin(u"gemini"_s, cb); }).value(u"ok"_s).toBool());
    }

    void pairWhatsAppFromTheComposer()
    {
        QTemporaryDir home, mockDir;
        Mock mock;
        if (!mock.start({u"--token"_s, u"tok"_s}, mockDir.path()))
            QSKIP("node is not available");
        Store store(home.path());
        Session session(&store);
        QJSEngine js;
        session.setScriptEngine(&js);
        QSignalSpy sheet(&session, &Session::whatsAppSheetRequested);
        session.applyProfile(mock.profile());
        QTRY_COMPARE_WITH_TIMEOUT(session.conn(), int(Session::Connected), 10'000);
        QTRY_COMPARE_WITH_TIMEOUT(session.selectedChatId(), u"d_welcome"_s, 5000);
        QTRY_VERIFY_WITH_TIMEOUT(session.hasCapability(u"whatsapp"_s), 5000);

        session.send(u"/WhatsApp"_s, {}, {});
        QCOMPARE(sheet.count(), 1);
        QVERIFY(mock.state()["sent"_L1].toArray().isEmpty());

        const auto call = [&js](auto run) {
            js.globalObject().deleteProperty(u"got"_s);
            run(js.evaluate(u"(function (r) { got = r })"_s));
            QTest::qWaitFor([&js] { return js.globalObject().hasProperty(u"got"_s); }, 6000);
            return js.globalObject().property(u"got"_s).toVariant().toMap();
        };

        QVariantMap status = call([&](QJSValue cb) { session.fetchWhatsApp(cb); });
        QVERIFY(status.value(u"available"_s).toBool());
        QVERIFY(!status.value(u"linked"_s).toBool());

        QVariantMap started = call([&](QJSValue cb) { session.startWhatsAppPairing(cb); });
        QVERIFY(started.value(u"ok"_s).toBool());
        QVERIFY(QByteArray::fromBase64(started.value(u"qrPng"_s).toByteArray()).startsWith("\x89PNG"));
        QCOMPARE(started.value(u"code"_s).toString(), u"WXYZ-2468"_s);

        QVariantMap finished = call([&](QJSValue cb) { session.finishWhatsAppPairing(cb); });
        QVERIFY(finished.value(u"ok"_s).toBool());
        QCOMPARE(finished.value(u"identity"_s).toString(), u"+44 7700 900123"_s);
        QVERIFY(call([&](QJSValue cb) { session.fetchWhatsApp(cb); }).value(u"linked"_s).toBool());
        QVERIFY(!call([&](QJSValue cb) { session.startWhatsAppPairing(cb); }).value(u"ok"_s).toBool());
    }

    void authGoesToAnOlderTalon()
    {
        QTemporaryDir home, mockDir;
        Mock mock;
        if (!mock.start({u"--token"_s, u"tok"_s, u"--no-commands"_s}, mockDir.path()))
            QSKIP("node is not available");
        Store store(home.path());
        Session session(&store);
        QSignalSpy sheet(&session, &Session::loginSheetRequested);
        QSignalSpy whatsApp(&session, &Session::whatsAppSheetRequested);
        session.applyProfile(mock.profile());
        QTRY_COMPARE_WITH_TIMEOUT(session.conn(), int(Session::Connected), 10'000);
        QTRY_COMPARE_WITH_TIMEOUT(session.selectedChatId(), u"d_welcome"_s, 5000);

        session.send(u"/auth"_s, {}, {});
        QTRY_COMPARE_WITH_TIMEOUT(mock.state()["sent"_L1].toArray().size(), 1, 5000);
        session.send(u"/whatsapp"_s, {}, {});
        QTRY_COMPARE_WITH_TIMEOUT(mock.state()["sent"_L1].toArray().size(), 2, 5000);
        QCOMPARE(sheet.count(), 0);
        QCOMPARE(whatsApp.count(), 0);
    }

    void pairLinkLabel()
    {
        const auto p = profileFromPairLink(
            u"talon://pair?u=https%3A%2F%2Fmesh.example.org&t=tok&f="_s
            + QString(64, u'a') + u"&n=Car%20phone"_s);
        QVERIFY(p.has_value());
        QCOMPARE(p->name, u"Car phone"_s);
        QCOMPARE(p->host, u"mesh.example.org"_s);
        // Without a label the connection is named for its host, as before.
        const auto bare = profileFromPairLink(u"talon://pair?u=http%3A%2F%2F192.168.1.5%3A19880&t=tok"_s);
        QVERIFY(bare.has_value());
        QCOMPARE(bare->name, u"192.168.1.5"_s);
        QVERIFY(isPairPageUrl(u"https://mesh.example.org/pair?grant=abc"_s));
        QVERIFY(!isPairPageUrl(u"https://mesh.example.org/pair"_s));
    }

    void endpointLists()
    {
        QString version;
        const QList<Endpoint> list = parseEndpoints(QJsonObject{
            {"v"_L1, u"abc"_s},
            {"list"_L1, QJsonArray{
                QJsonObject{{"url"_L1, u"https://mesh.example.org"_s}},
                QJsonObject{{"url"_L1, u"https://mesh.example.org"_s},
                            {"dial"_L1, u"203.0.113.7:443"_s}, {"label"_L1, u"direct v4"_s}},
                QJsonObject{{"url"_L1, u"https://mesh.example.org"_s},
                            {"dial"_L1, u"[2001:db8::1]:443"_s}},
                QJsonObject{{"url"_L1, u"https://mesh.example.net"_s}},
                // Dropped: a name where an address belongs, no port, not a URL.
                QJsonObject{{"url"_L1, u"https://mesh.example.org"_s}, {"dial"_L1, u"evil.example:443"_s}},
                QJsonObject{{"url"_L1, u"https://mesh.example.org"_s}, {"dial"_L1, u"203.0.113.7"_s}},
                QJsonObject{{"url"_L1, u"ftp://mesh.example.org"_s}},
            }}}, &version);
        QCOMPARE(version, u"abc"_s);
        QCOMPARE(list.size(), 4);

        Profile p = Profile::defaults();
        p.local = false;
        p.host = u"mesh.example.org"_s;
        p.tls = true;
        p.port = 443;
        p.endpoints = list;
        // No pin, no fallbacks: first-use trust belongs to the configured
        // address alone.
        QVERIFY(p.usableEndpoints().isEmpty());
        p.fingerprint = QString(64, u'a');
        // The daemon's own public address is where we already are.
        QCOMPARE(p.usableEndpoints().size(), 3);
        const auto via = p.viaEndpoint(list.at(1));
        QVERIFY(via.has_value());
        QCOMPARE(via->host, u"mesh.example.org"_s);
        QCOMPARE(via->dial, u"203.0.113.7:443"_s);
        QVERIFY(via->enforcesPin());
        // Survives the settings file.
        const Profile back = Profile::fromJson(p.toJson(false));
        QCOMPARE(back.endpoints, list);
        QCOMPARE(back.endpointsVersion, QString());
        p.tls = false;
        QVERIFY(p.usableEndpoints().isEmpty());
    }

    void fallbackEndpoints()
    {
        if (!haveOpenssl())
            QSKIP("openssl is not available");
        QTemporaryDir home, certs, otherCerts;
        Mock fallback, stranger, primary;
        if (!fallback.start({u"--tls"_s}, certs.path()))
            QSKIP("node is not available");
        QVERIFY(stranger.start({u"--tls"_s}, otherCerts.path()));
        const int fallbackPort = fallback.info["port"_L1].toInt();
        // Two fallbacks: one that is some other server entirely, and the
        // real one under a name that doesn't resolve, dialled by address.
        const QJsonArray advertised{
            QJsonObject{{"url"_L1, u"https://127.0.0.1:%1"_s.arg(stranger.info["port"_L1].toInt())}},
            QJsonObject{{"url"_L1, u"https://bridge.invalid:%1"_s.arg(fallbackPort)},
                        {"dial"_L1, u"127.0.0.1:%1"_s.arg(fallbackPort)}, {"label"_L1, u"direct"_s}},
        };
        QVERIFY(primary.start({u"--tls"_s, u"--endpoints"_s,
                               QString::fromUtf8(QJsonDocument(advertised).toJson(QJsonDocument::Compact))},
                              certs.path()));
        const QString pin = primary.info["fingerprint"_L1].toString();
        QCOMPARE(fallback.info["fingerprint"_L1].toString(), pin);
        QVERIFY(stranger.info["fingerprint"_L1].toString() != pin);
        const int primaryPort = primary.info["port"_L1].toInt();

        Store store(home.path());
        Session session(&store);
        MeshService mesh(&store, &session);
        session.setFailbackIntervalMs(400);
        store.setPref(u"meshSharing"_s, true);
        session.applyProfile(primary.profile());
        QTRY_COMPARE_WITH_TIMEOUT(session.conn(), int(Session::Connected), 10'000);
        // The list arrives with the mesh registration.
        QTRY_COMPARE_WITH_TIMEOUT(store.activeProfileMeta().usableEndpoints().size(), 2, 5000);
        QVERIFY(!session.endpointVariant()[u"fallback"_s].toBool());

        primary.stop();
        QTRY_VERIFY_WITH_TIMEOUT(session.conn() == Session::Connected
                                     && session.activeEndpoint().port == fallbackPort, 20'000);
        QCOMPARE(session.activeEndpoint().host, u"bridge.invalid"_s);
        QVERIFY(session.endpointVariant()[u"fallback"_s].toBool());
        // The stranger was refused at the handshake and changed nothing.
        QCOMPARE(store.activeProfileMeta().fingerprint, pin);
        QVERIFY(stranger.state()["streams"_L1].toArray().isEmpty());
        QCOMPARE(fallback.state()["streams"_L1].toArray().size(), 1);

        // The configured address comes back, and so does the session.
        Mock again;
        QVERIFY(again.start({u"--tls"_s, u"--port"_s, QString::number(primaryPort)}, certs.path()));
        QTRY_VERIFY_WITH_TIMEOUT(session.conn() == Session::Connected
                                     && session.activeEndpoint().port == primaryPort, 20'000);
        QVERIFY(!session.endpointVariant()[u"fallback"_s].toBool());
    }

    void sseParserLargeAndRunaway()
    {
        // One big event in small pieces comes out whole.
        SseParser p;
        const QByteArray payload(3 * 1024 * 1024, 'x');
        const QByteArray frame = "data: " + payload + "\n\n";
        QByteArrayList got;
        for (qsizetype i = 0; i < frame.size(); i += 8192)
            got += p.feed(frame.mid(i, 8192));
        QCOMPARE(got.size(), 1);
        QCOMPARE(got.first().size(), payload.size());
        // A stream that never ends its line is dropped, not kept forever,
        // and the parser still works afterwards.
        SseParser q;
        const QByteArray junk(8 * 1024 * 1024, 'j');
        for (int i = 0; i < 9; ++i)
            QVERIFY(q.feed(junk).isEmpty());
        QCOMPARE(q.feed("\ndata: ok\n\n"), QByteArrayList{"ok"});
    }

    void movingOverAFile()
    {
        QTemporaryDir dir;
        const auto write = [&](const QString &name, const QByteArray &bytes) {
            QFile f(dir.filePath(name));
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(bytes);
        };
        const auto read = [&](const QString &name) {
            QFile f(dir.filePath(name));
            return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray("<missing>");
        };
        write(u"new"_s, "new");
        write(u"old"_s, "old");
        QVERIFY(moveOver(dir.filePath(u"new"_s), dir.filePath(u"old"_s)));
        QCOMPARE(read(u"old"_s), QByteArray("new"));
        QVERIFY(!QFile::exists(dir.filePath(u"new"_s)));
        // A move that can't happen leaves what was there.
        QVERIFY(!moveOver(dir.filePath(u"nothing"_s), dir.filePath(u"old"_s)));
        QCOMPARE(read(u"old"_s), QByteArray("new"));
    }

    void execTimeoutStopsWhatItStarted()
    {
#if defined(Q_OS_UNIX)
        QTemporaryDir dir;
        DeviceExec exec;
        CommandOutcome outcome;
        bool done = false;
        // The shell starts a child and waits on it; the child outlives the
        // shell unless the whole group is stopped.
        const QString pidFile = dir.filePath(u"pid"_s);
        exec.handle(u"exec"_s,
                    {{"cmd"_L1, u"sleep 60 & echo $! > '%1'; wait"_s.arg(pidFile)},
                     {"timeoutMs"_L1, 1000}},
                    [&](const CommandOutcome &o) {
                        outcome = o;
                        done = true;
                    });
        QTRY_VERIFY_WITH_TIMEOUT(done, 10'000);
        QVERIFY(!outcome.ok);
        QFile f(pidFile);
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QByteArray pid = f.readAll().trimmed();
        QVERIFY(!pid.isEmpty());
        QTRY_VERIFY_WITH_TIMEOUT(!QFile::exists(u"/proc/"_s + QString::fromLatin1(pid)), 5000);
#else
        QSKIP("process groups are a Unix matter");
#endif
    }

    void meshRunsACommandOnce()
    {
        QTemporaryDir home, mockDir;
        Mock mock;
        if (!mock.start({}, mockDir.path()))
            QSKIP("node is not available");
        Store store(home.path());
        Session session(&store);
        MeshService mesh(&store, &session);
        store.setPref(u"meshSharing"_s, true);
        session.applyProfile(mock.profile());
        QTRY_VERIFY_WITH_TIMEOUT(mesh.registered(), 10'000);
        const QJsonObject frame{{"kind"_L1, u"device_command"_s}, {"id"_L1, u"cmd_twice"_s},
                                {"deviceId"_L1, mesh.deviceId()}, {"name"_L1, u"status"_s},
                                {"params"_L1, QJsonObject()}};
        mock.emitEvent(frame);
        mock.emitEvent(frame);
        const auto answers = [&] {
            int n = 0;
            for (const auto &v : mock.state()["commandResults"_L1].toArray())
                n += v.toObject()["commandId"_L1].toString() == "cmd_twice"_L1;
            return n;
        };
        QTRY_COMPARE_WITH_TIMEOUT(answers(), 1, 5000);
        QTest::qWait(400);
        QCOMPARE(answers(), 1);
    }

    void deviceControlLimits()
    {
        QTemporaryDir allowed, outside, home, mockDir;
        QVERIFY(QDir(allowed.path()).mkpath(u"sub"_s));
        {
            QFile secret(outside.filePath(u"secret"_s));
            QVERIFY(secret.open(QIODevice::WriteOnly));
        }
        const QStringList folders{allowed.path()};
        // A link inside the allowed folder that leads out of it.
#if defined(Q_OS_WIN)
#  ifndef SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE
#    define SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE 0x2
#  endif
        const QString linkNative = QDir::toNativeSeparators(allowed.filePath(u"escape"_s));
        const QString targetNative = QDir::toNativeSeparators(outside.path());
        const bool linked = CreateSymbolicLinkW(reinterpret_cast<LPCWSTR>(linkNative.utf16()),
                                                reinterpret_cast<LPCWSTR>(targetNative.utf16()),
                                                SYMBOLIC_LINK_FLAG_DIRECTORY | SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)
                         || CreateSymbolicLinkW(reinterpret_cast<LPCWSTR>(linkNative.utf16()),
                                                reinterpret_cast<LPCWSTR>(targetNative.utf16()),
                                                SYMBOLIC_LINK_FLAG_DIRECTORY);
        QVERIFY(linked);
#else
        const bool linked = QFile::link(outside.path(), allowed.filePath(u"escape"_s));
        QVERIFY(linked);
#endif
        QVERIFY(!MeshService::pathAllowed(allowed.filePath(u"escape/secret"_s), folders));
        QVERIFY(!MeshService::pathAllowed(allowed.filePath(u"escape/not-yet"_s), folders));

        QVERIFY(MeshService::pathAllowed(allowed.filePath(u"sub/new.txt"_s), folders));
        QVERIFY(MeshService::pathAllowed(allowed.path(), folders));
        QVERIFY(!MeshService::pathAllowed(outside.filePath(u"secret"_s), folders));
        QVERIFY(!MeshService::pathAllowed(allowed.filePath(u"../x"_s), folders));
        // A sibling whose name merely starts the same way is not inside.
        QVERIFY(!MeshService::pathAllowed(allowed.path() + u"-other/file"_s, folders));
        QVERIFY(MeshService::pathAllowed(outside.filePath(u"secret"_s), {}));

        Mock mock;
        if (!mock.start({}, mockDir.path()))
            QSKIP("node is not available");
        Store store(home.path());
        Session session(&store);
        MeshService mesh(&store, &session);
        store.setPref(u"meshSharing"_s, true);
        session.applyProfile(mock.profile());
        QTRY_VERIFY_WITH_TIMEOUT(mesh.registered(), 10'000);
        mesh.setDeviceControl(true);
        store.setPref(u"meshFolders"_s, folders);
        store.setPref(u"meshAllowExec"_s, false);

        // What is switched off isn't offered...
        QTRY_VERIFY_WITH_TIMEOUT(!mock.state()["registrations"_L1].toArray().last().toObject()
                                      ["capabilities"_L1].toVariant().toStringList().contains(u"exec"_s), 5000);
        QVERIFY(mesh.capabilities().contains(u"read_file"_s));

        const auto run = [&](const QString &id, const QString &name, const QJsonObject &params) {
            mock.emitEvent({{"kind"_L1, u"device_command"_s}, {"id"_L1, id},
                            {"deviceId"_L1, mesh.deviceId()}, {"name"_L1, name},
                            {"params"_L1, params}});
            QJsonObject found;
            const auto look = [&] {
                for (const auto &v : mock.state()["commandResults"_L1].toArray()) {
                    if (v.toObject()["commandId"_L1].toString() == id)
                        found = v.toObject();
                }
                return !found.isEmpty();
            };
            [&] { QTRY_VERIFY_WITH_TIMEOUT(look(), 5000); }();
            return found;
        };
        // ...and is refused if asked for anyway.
        QVERIFY(!run(u"c1"_s, u"exec"_s, {{"cmd"_L1, u"true"_s}})["ok"_L1].toBool());
        QVERIFY(run(u"c2"_s, u"list_dir"_s, {{"path"_L1, allowed.path()}})["ok"_L1].toBool());
        const QJsonObject refused = run(u"c3"_s, u"read_file"_s,
                                        {{"path"_L1, outside.filePath(u"secret"_s)}});
        QVERIFY(!refused["ok"_L1].toBool());
        QVERIFY(refused["message"_L1].toString().contains(u"outside the folders"_s));
        QVERIFY(!run(u"c4"_s, u"move"_s, {{"from"_L1, allowed.filePath(u"sub"_s)},
                                          {"to"_L1, outside.filePath(u"sub"_s)}})["ok"_L1].toBool());
        QVERIFY(QFileInfo::exists(allowed.filePath(u"sub"_s)));
    }

    void sealedBox()
    {
        const crypto::BoxKeys keys = crypto::boxKeys();
        const QByteArray sealed = crypto::sealTo(keys.publicKey, "a token");
        QVERIFY(!sealed.contains("a token"));
        QCOMPARE(crypto::openBox(keys.secretKey, sealed).value_or("<none>"), QByteArray("a token"));
        // Two sealings of the same thing differ, and neither opens for
        // another key or after being altered.
        QVERIFY(crypto::sealTo(keys.publicKey, "a token") != sealed);
        QVERIFY(!crypto::openBox(crypto::boxKeys().secretKey, sealed));
        QByteArray bent = sealed;
        bent[bent.size() - 1] = char(bent.back() ^ 1);
        QVERIFY(!crypto::openBox(keys.secretKey, bent));
        QVERIFY(!crypto::openBox(keys.secretKey, sealed.left(20)));
    }

    void credentialsSealedToTheLock()
    {
        QTemporaryDir home;
        const crypto::BoxKeys keys = crypto::boxKeys();
        bool unlocked = true;
        bool sealing = true;
        const auto arm = [&](Store &store) {
            store.secretsSealed = [&] { return sealing; };
            store.secretSeal = [&](const QByteArray &plain) {
                return crypto::sealTo(keys.publicKey, plain);
            };
            store.secretOpen = [&](const QByteArray &sealed) {
                return unlocked ? crypto::openBox(keys.secretKey, sealed) : std::nullopt;
            };
        };
        const auto onDisk = [&](const QString &id) {
            return SecretStore::instance().read(u"profile/"_s + id);
        };
        QString id;
        {
            Store store(home.path());
            arm(store);
            Profile p = Profile::defaults();
            p.local = false;
            p.host = u"bridge.example.org"_s;
            p.token = u"s3cret-token"_s;
            p.clientP12 = "p12-bytes";
            store.saveProfile(p, true);
            id = store.activeProfileId();
            QVERIFY(!onDisk(id).contains("s3cret-token"));
            QVERIFY(QJsonDocument::fromJson(onDisk(id)).object().contains("sealed"_L1));
            QCOMPARE(store.activeProfile().token, u"s3cret-token"_s);

            // The app locks while running: what it already read stays
            // usable, even after something else rewrites the profile list.
            unlocked = false;
            store.setProfileEndpoints(id, {Endpoint{u"https://other.example.org"_s, {}, {}}}, u"v1"_s);
            QVERIFY(!store.secretsLocked());
            QCOMPARE(store.activeProfile().token, u"s3cret-token"_s);
            // A credential rotated while locked is put away without the key
            // that reads it, and keeps the certificate beside it.
            Profile rotated = store.activeProfile();
            rotated.token = u"rotated-token"_s;
            store.saveProfile(rotated, true);
            QVERIFY(!onDisk(id).contains("rotated-token"));
        }
        {
            // A fresh start, still locked: nothing to read, and saving the
            // profile must not wipe what is sealed.
            Store store(home.path());
            arm(store);
            QVERIFY(store.secretsLocked());
            QVERIFY(store.activeProfile().token.isEmpty());
            QVERIFY(store.activeProfileMeta().certStored);
            store.saveProfile(store.activeProfile(), true);
            QVERIFY(QJsonDocument::fromJson(onDisk(id)).object().contains("sealed"_L1));

            unlocked = true;
            store.invalidateSecrets();
            QVERIFY(!store.secretsLocked());
            QCOMPARE(store.activeProfile().token, u"rotated-token"_s);
            QCOMPARE(store.activeProfile().clientP12, QByteArray("p12-bytes"));

            // The lock is removed: credentials go back to being stored plainly.
            sealing = false;
            store.resealSecrets();
            QVERIFY(onDisk(id).contains("rotated-token"));
            sealing = true;
            store.resealSecrets();
            QVERIFY(!onDisk(id).contains("rotated-token"));
        }
    }

    void certificateBundleFormats()
    {
        if (!haveOpenssl())
            QSKIP("openssl is not available");
        QTemporaryDir dir;
        const auto openssl = [&](const QStringList &args) {
            QProcess p;
            p.setWorkingDirectory(dir.path());
            p.start(u"openssl"_s, args);
            return p.waitForFinished(30'000) && p.exitCode() == 0;
        };
        QVERIFY(openssl({u"req"_s, u"-x509"_s, u"-newkey"_s, u"rsa:2048"_s, u"-nodes"_s,
                         u"-keyout"_s, u"k.pem"_s, u"-out"_s, u"c.pem"_s, u"-days"_s, u"2"_s,
                         u"-subj"_s, u"/CN=talos-test"_s}));
        const QStringList exportArgs{u"pkcs12"_s, u"-export"_s, u"-in"_s, u"c.pem"_s,
                                     u"-inkey"_s, u"k.pem"_s, u"-passout"_s, u"pass:pw"_s};
        const auto bytes = [&](const QString &name) {
            QFile f(dir.filePath(name));
            return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
        };
        QString why;

        // What OpenSSL 3 writes by default: AES-256 with PBKDF2.
        QVERIFY(openssl(exportArgs + QStringList{u"-out"_s, u"modern.p12"_s}));
        QVERIFY(BridgeClient::checkPkcs12(bytes(u"modern.p12"_s), u"pw"_s, &why));

        // What OpenSSL 1 wrote, and what `-legacy` still writes: RC2 and
        // 3DES, which OpenSSL 3 only reads once its legacy provider is on.
        if (!openssl(exportArgs + QStringList{u"-legacy"_s, u"-out"_s, u"legacy.p12"_s}))
            QSKIP("this openssl cannot write a legacy bundle");
        QVERIFY2(BridgeClient::checkPkcs12(bytes(u"legacy.p12"_s), u"pw"_s, &why),
                 qPrintable(why));
        QVERIFY(!BridgeClient::checkPkcs12(bytes(u"legacy.p12"_s), u"wrong"_s, &why));
        QCOMPARE(why, u"That password doesn't open this certificate."_s);
        // Not a bundle at all, and nothing at all, each say so.
        QVERIFY(!BridgeClient::checkPkcs12(bytes(u"c.pem"_s), u"pw"_s, &why));
        QVERIFY2(why.contains(u"isn't a PKCS#12"_s), qPrintable(why));
        QVERIFY(!BridgeClient::checkPkcs12(QByteArray(), u"pw"_s, &why));
        QVERIFY(why.contains(u"empty"_s));
        // Turning the legacy provider on must not cost the modern one.
        QVERIFY(BridgeClient::checkPkcs12(bytes(u"modern.p12"_s), u"pw"_s, &why));
    }

    void mutualTlsAndBridgeLinks()
    {
        if (!haveOpenssl())
            QSKIP("openssl is not available");
        QTemporaryDir home, certs, downloads;
        Mock mock;
        if (!mock.start({u"--mtls"_s, u"--token"_s, u"tok"_s}, certs.path()))
            QSKIP("node is not available");
        const QByteArray p12 = mock.p12();
        const QString password = mock.info["p12Password"_L1].toString();
        QVERIFY(!p12.isEmpty());

        QString why;
        QVERIFY(BridgeClient::checkPkcs12(p12, password, &why));
        QVERIFY(!BridgeClient::checkPkcs12(p12, u"wrong"_s, &why));
        QVERIFY(!why.isEmpty());

        Store store(home.path());
        Session session(&store);
        BridgeLinks links(&session, &store);

        // Without the certificate the proxy refuses the handshake, and the
        // error says what to do about it. No retry loop.
        Profile p = mock.profile();
        p.fingerprint = mock.info["fingerprint"_L1].toString();
        session.applyProfile(p);
        QTRY_COMPARE_WITH_TIMEOUT(session.conn(), int(Session::Error), 10'000);
        QVERIFY2(session.connFatal(), qPrintable(session.connError()));
        QVERIFY(session.connError().contains(u"client certificate"_s));

        p.clientP12 = p12;
        p.clientP12Password = password;
        session.applyProfile(p);
        QTRY_COMPARE_WITH_TIMEOUT(session.conn(), int(Session::Connected), 10'000);
        QTRY_COMPARE_WITH_TIMEOUT(session.chatCount(), 4, 5000);

        // Which links belong to the bridge.
        const QString base = session.client()->endpoint().baseUrl();
        QCOMPARE(links.inspect(base + u"/download"_s).value(u"kind"_s).toString(), u"bridge"_s);
        QCOMPARE(links.inspect(base + u"/secret?grant=live-grant"_s).value(u"kind"_s).toString(),
                 u"secret"_s);
        QCOMPARE(links.inspect(u"https://example.com/download"_s).value(u"kind"_s).toString(),
                 u"external"_s);
        QCOMPARE(links.inspect(u"talon://pair?u=http://10.0.0.2&t=a"_s).value(u"kind"_s).toString(),
                 u"pair"_s);
        // Same host, another port, is another server.
        QVERIFY(!links.isBridgeUrl(QUrl(u"https://127.0.0.1:1/download"_s)));

        // A file on the bridge, fetched over the mTLS connection and saved
        // under the name the server gave it.
        links.setDownloadDir(downloads.path());
        const QString expected = downloads.filePath(u"talon-report.txt"_s);
        links.download(base + u"/download"_s, {});
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(expected), 10'000);
        QFile got(expected);
        QVERIFY(got.open(QIODevice::ReadOnly));
        QCOMPARE(got.readAll(), QByteArray("talon mock download\n").repeated(64));
        // A second copy never overwrites the first.
        links.download(base + u"/download"_s, {});
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(downloads.filePath(u"talon-report (1).txt"_s)),
                                 10'000);

        // The secret-drop form, answered natively: the value goes straight
        // to the bridge and the grant is spent.
        links.submitSecretDrop(base + u"/secret?grant=live-grant"_s, u"hunter2"_s, {});
        QTRY_COMPARE_WITH_TIMEOUT(mock.state()["secrets"_L1].toArray().size(), 1, 5000);
        const QJsonObject stored = mock.state()["secrets"_L1].toArray().first().toObject();
        QCOMPARE(stored["name"_L1].toString(), u"wifi-password"_s);
        QCOMPARE(stored["sha256"_L1].toString(),
                 QString::fromLatin1(QCryptographicHash::hash("hunter2", QCryptographicHash::Sha256)
                                         .toHex()));
    }

    void meshDevice()
    {
        QTemporaryDir home, mockDir, work;
        Mock mock;
        if (!mock.start({}, mockDir.path()))
            QSKIP("node is not available");
        Store store(home.path());
        Session session(&store);
        MeshService mesh(&store, &session);
        QSignalSpy rings(&mesh, &MeshService::ringRequested);
        store.setPref(u"meshSharing"_s, true);
        session.applyProfile(mock.profile());
        QTRY_COMPARE_WITH_TIMEOUT(session.conn(), int(Session::Connected), 10'000);
        QTRY_VERIFY_WITH_TIMEOUT(mesh.registered(), 10'000);
        const QString me = mesh.deviceId();
        QVERIFY(!me.isEmpty());

        const auto lastRegistration = [&] {
            return mock.state()["registrations"_L1].toArray().last().toObject();
        };
        QCOMPARE(lastRegistration()["id"_L1].toString(), me);
        QCOMPARE(lastRegistration()["capabilities"_L1].toArray().size(), 3);

        const auto command = [&](const QString &id, const QString &name, const QJsonObject &params,
                                 const QString &target = {}) {
            mock.emitEvent({{"kind"_L1, u"device_command"_s}, {"id"_L1, id},
                            {"deviceId"_L1, target.isEmpty() ? me : target},
                            {"name"_L1, name}, {"params"_L1, params}});
        };
        const auto result = [&](const QString &id) {
            for (const auto &v : mock.state()["commandResults"_L1].toArray()) {
                if (v.toObject()["commandId"_L1].toString() == id)
                    return v.toObject();
            }
            return QJsonObject();
        };
        const auto wait = [&](const QString &id) {
            [&] { QTRY_VERIFY_WITH_TIMEOUT(!result(id).isEmpty(), 10'000); }();
            return result(id);
        };

        // Core commands work without device control.
        command(u"c-status"_s, u"status"_s, {});
        const QJsonObject status = wait(u"c-status"_s);
        QVERIFY(status["ok"_L1].toBool());
        for (const char *key : {"name", "platform", "appVersion"})
            QVERIFY(status["data"_L1].toObject().contains(QLatin1StringView(key)));
        command(u"c-ring"_s, u"ring"_s, {{"message"_L1, u"where are you"_s}});
        QVERIFY(wait(u"c-ring"_s)["ok"_L1].toBool());
        QCOMPARE(rings.size(), 1);
        QCOMPARE(rings.first().first().toString(), u"where are you"_s);

        // Shell access is refused until the user grants it for this bridge.
        command(u"c-denied"_s, u"exec"_s, {{"cmd"_L1, u"echo no"_s}});
        const QJsonObject denied = wait(u"c-denied"_s);
        QVERIFY(!denied["ok"_L1].toBool());
        QVERIFY(denied["message"_L1].toString().contains(u"disabled"_s));

        // A command addressed to another device is none of ours.
        command(u"c-other"_s, u"status"_s, {}, u"dev_someone_else"_s);

        mesh.setDeviceControl(true);
        // The file commands and transfers, plus update_node where this
        // program can replace itself (a build tree can).
        const int granted = 13 + (mesh.canUpdateSelf() ? 1 : 0);
        QTRY_COMPARE_WITH_TIMEOUT(lastRegistration()["capabilities"_L1].toArray().size(), granted,
                                  10'000);
        command(u"c-exec"_s, u"exec"_s, {{"cmd"_L1, u"echo conformance"_s}, {"cwd"_L1, work.path()}});
        const QJsonObject ran = wait(u"c-exec"_s);
        QVERIFY(ran["ok"_L1].toBool());
        QCOMPARE(ran["data"_L1].toObject()["stdout"_L1].toString().trimmed(), u"conformance"_s);
        QCOMPARE(ran["deviceId"_L1].toString(), me);

        // Local approval can refuse, and the refusal reaches the daemon.
        mesh.approver = [](const QString &, const QString &, auto decide) {
            decide(u"Denied on the device."_s);
        };
        command(u"c-refused"_s, u"exec"_s, {{"cmd"_L1, u"touch %1"_s.arg(work.filePath(u"never"_s))}});
        QVERIFY(!wait(u"c-refused"_s)["ok"_L1].toBool());
        QVERIFY(!QFile::exists(work.filePath(u"never"_s)));
        mesh.approver = nullptr;

        command(u"c-unknown"_s, u"install_apk"_s, {{"path"_L1, u"/x.apk"_s}});
        QVERIFY(!wait(u"c-unknown"_s)["ok"_L1].toBool());

        // update_node with what the daemon would pick by default, a
        // talon-node binary: verified, recognised as not ours, refused.
        if (mesh.canUpdateSelf()) {
            const QString node = work.filePath(u"talon-node"_s);
            QFile fake(node);
            QVERIFY(fake.open(QIODevice::WriteOnly));
            fake.write("not this program");
            fake.close();
            command(u"c-update"_s, u"update_node"_s,
                    {{"path"_L1, node},
                     {"sha256"_L1, QString::fromLatin1(QCryptographicHash::hash(
                                       "not this program", QCryptographicHash::Sha256).toHex())}});
            const QJsonObject update = wait(u"c-update"_s);
            QVERIFY(!update["ok"_L1].toBool());
            QVERIFY2(update["message"_L1].toString().contains(u"not a Talos build"_s),
                     qPrintable(update["message"_L1].toString()));
            QCOMPARE(selfupdate::versionOf(QCoreApplication::applicationFilePath()),
                     QStringLiteral(TALOS_VERSION));
        }
        // Screen control is off unless the app supplies it and the user
        // turned it on.
        command(u"c-screen"_s, u"computer"_s, {{"action"_L1, u"screenshot"_s}});
        QVERIFY(!wait(u"c-screen"_s)["ok"_L1].toBool());

        // Streamed transfers, checked by digest both ways.
        const QByteArray body = "conformance\n";
        const QString digest = QString::fromLatin1(
            QCryptographicHash::hash(body, QCryptographicHash::Sha256).toHex());
        mock.emitEvent({{"__transfer"_L1, QJsonObject{{"token"_L1, u"tok_dn"_s},
                                                       {"body"_L1, QString::fromUtf8(body)}}}});
        mock.emitEvent({{"__transfer"_L1, QJsonObject{{"token"_L1, u"tok_up"_s}}}});
        const QString dest = work.filePath(u"sub/downloaded.bin"_s);
        command(u"c-down"_s, u"download_file"_s,
                {{"token"_L1, u"tok_dn"_s}, {"path"_L1, dest}, {"sha256"_L1, digest}});
        const QJsonObject down = wait(u"c-down"_s);
        QVERIFY2(down["ok"_L1].toBool(), qPrintable(down["message"_L1].toString()));
        QCOMPARE(down["data"_L1].toObject()["sha256"_L1].toString(), digest);
        QFile got(dest);
        QVERIFY(got.open(QIODevice::ReadOnly));
        QCOMPARE(got.readAll(), body);
        QVERIFY(!QFile::exists(dest + u".part"_s));

        // A body that doesn't match the promised digest is discarded.
        mock.emitEvent({{"__transfer"_L1, QJsonObject{{"token"_L1, u"tok_bad"_s},
                                                       {"body"_L1, u"tampered"_s}}}});
        const QString bad = work.filePath(u"bad.bin"_s);
        command(u"c-bad"_s, u"download_file"_s,
                {{"token"_L1, u"tok_bad"_s}, {"path"_L1, bad}, {"sha256"_L1, digest}});
        QVERIFY(!wait(u"c-bad"_s)["ok"_L1].toBool());
        QVERIFY(!QFile::exists(bad) && !QFile::exists(bad + u".part"_s));

        command(u"c-up"_s, u"upload_file"_s, {{"token"_L1, u"tok_up"_s}, {"path"_L1, dest}});
        const QJsonObject up = wait(u"c-up"_s);
        QVERIFY2(up["ok"_L1].toBool(), qPrintable(up["message"_L1].toString()));
        QCOMPARE(up["data"_L1].toObject()["sha256"_L1].toString(), digest);
        const QJsonObject received = mock.state()["transfers"_L1].toArray().last().toObject();
        QCOMPARE(received["sha256"_L1].toString(), digest);
        QCOMPARE(received["deviceId"_L1].toString(), me);

        QVERIFY(result(u"c-other"_s).isEmpty());

        // Everything that ran is in the audit trail, newest first, and the
        // trail never holds a transfer token.
        const QVariantList audit = mesh.audit();
        QVERIFY(audit.size() >= 8);
        QCOMPARE(audit.first().toMap().value(u"name"_s).toString(), u"upload_file"_s);
        QFile trail(home.filePath(u"data/mesh-audit.jsonl"_s));
        QVERIFY(trail.open(QIODevice::ReadOnly));
        QVERIFY(!trail.readAll().contains("tok_"));

        // Turning sharing off stops answering.
        store.setPref(u"meshSharing"_s, false);
        command(u"c-off"_s, u"status"_s, {});
        QTest::qWait(500);
        QVERIFY(result(u"c-off"_s).isEmpty());
    }

private:
    static void SecretStore_readCheck(const QString &id, bool *found);
};


void CoreTest::SecretStore_readCheck(const QString &id, bool *found)
{
    SecretStore::instance().read(u"profile/"_s + id, found);
}

QTEST_GUILESS_MAIN(CoreTest)
#include "tst_core.moc"
