#include "http_range_record_client.h"

#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTcpSocket>
#include <QThreadStorage>
#include <algorithm>
#include <limits>

namespace {
constexpr int connectTimeoutMs = 2500;
constexpr int transferDeadlineMs = 10000;
constexpr qint64 maxResponse = 64LL * 1024 * 1024;

struct Connection {
    QTcpSocket socket;
    QByteArray authority;
    Connection() { socket.setReadBufferSize(512 * 1024); }
};

QThreadStorage<Connection *> &connectionStorage()
{
    static QThreadStorage<Connection *> storage;
    return storage;
}

bool safePath(const QString &path)
{
    if (path.contains('\\') || path.contains(QChar::Null)) return false;
    for (const QString &part : path.split('/'))
        if (part == "." || part == "..") return false;
    return true;
}
}

bool HttpRangeRecordClient::isHttp(const QString &path)
{
    return path.startsWith(QLatin1String("http://"), Qt::CaseInsensitive);
}

QUrl HttpRangeRecordClient::parseHttpRootUrl(const QString &root)
{
    QUrl url(root.trimmed());
    if (!url.isValid() || url.scheme() != "http" || url.host().isEmpty() ||
        !url.userInfo().isEmpty() || url.hasQuery() || url.hasFragment() ||
        url.port(9088) == 0 || !safePath(url.path())) return {};
    url.setPort(url.port(9088));
    url.setPath({});
    return url;
}

HttpRangeRecordClient::HttpRangeRecordClient(const QString &root)
    : m_origin(parseHttpRootUrl(root)), m_base(QUrl(root.trimmed()).path())
{
    if (m_base.startsWith('/')) m_base.remove(0, 1);
    if (m_base == "files") m_base.clear();
    else if (m_base.startsWith("files/")) m_base.remove(0, 6);
    while (m_base.endsWith('/')) m_base.chop(1);
}

QString HttpRangeRecordClient::fileUrl(const QString &relative) const
{
    if (m_origin.isEmpty() || !safePath(relative)) return {};
    QUrl url = m_origin;
    url.setPath("/files/" + m_base + ((!m_base.isEmpty() && !relative.isEmpty()) ? "/" : "") + relative,
                QUrl::DecodedMode);
    return url.toString(QUrl::FullyEncoded);
}

HttpRangeRecordClient::Reply HttpRangeRecordClient::request(
    const QByteArray &method, const QString &relative, qint64 offset, qint64 length, const QByteArray &data) const
{
    if (m_origin.isEmpty() || !safePath(relative))
        return {0, -1, {}, QStringLiteral("HTTP 记录地址无效"), false};
    const bool listing = method == "LIST";
    const QString requested = relative.isEmpty() ? m_base :
                              m_base.isEmpty() ? relative : m_base + QLatin1Char('/') + relative;
    QByteArray encodedPath = "/files/";
    if (!requested.isEmpty()) {
        const QStringList segs = requested.split(QLatin1Char('/'), Qt::SkipEmptyParts);
        for (int i = 0; i < segs.size(); ++i) {
            if (i > 0) encodedPath += '/';
            encodedPath += QUrl::toPercentEncoding(segs.at(i));
        }
    }
    const QByteArray target = listing ? "/api/ls?path=" + QUrl::toPercentEncoding(m_base)
                                      : encodedPath;
    const QByteArray host = m_origin.authority(QUrl::FullyEncoded).toLatin1();
    QByteArray req = (listing ? QByteArray("GET") : method) + " " + target + " HTTP/1.1\r\nHost: " +
                     host + "\r\nConnection: keep-alive\r\nAccept-Encoding: identity\r\n";
    if (offset >= 0)
        req += "Range: bytes=" + QByteArray::number(offset) + "-" + QByteArray::number(offset+length-1) + "\r\n";
    if (method == "PUT")
        req += "Content-Type: application/json\r\nContent-Length: " + QByteArray::number(data.size()) + "\r\n";
    req += "\r\n";
    req += data;

    // QThreadStorage destroys each thread's socket cleanly before QThread / QCoreApplication teardown.
    auto &storage = connectionStorage();
    if (!storage.hasLocalData())
        storage.setLocalData(new Connection());
    Connection &connection = *storage.localData();
    auto &socket = connection.socket;
    QElapsedTimer timer;
    timer.start();
    const auto remaining = [&] { return qMax(0, transferDeadlineMs - int(timer.elapsed())); };
    const auto fail = [&](const QString &message, bool netErr = true, int httpStatus = 0) {
        socket.abort();
        return Reply{httpStatus, -1, {}, message, netErr};
    };
    if (connection.authority != host) {
        socket.abort();
        connection.authority = host;
    }
    // A server may silently expire an idle connection. Retry only before a response.
    for (int attempt = 0; attempt < 2; ++attempt) {
        const bool reuse = socket.state() == QAbstractSocket::ConnectedState;
        if (!reuse) {
            socket.abort();
            socket.connectToHost(m_origin.host(), quint16(m_origin.port()));
            if (!socket.waitForConnected(qMin(connectTimeoutMs, remaining())))
                return fail(socket.errorString(), true);
        }
        if (socket.write(req) == req.size() && (socket.bytesAvailable() || socket.waitForReadyRead(remaining())))
            break;
        if (!reuse || attempt || !remaining()) return fail(socket.errorString(), true);
        socket.abort();
    }

    QByteArray header;
    while (!header.endsWith("\r\n\r\n")) {
        if (header.size() >= 32768 || !remaining()) return fail(QStringLiteral("HTTP 响应头过长或超时"), true);
        if (!socket.bytesAvailable() && !socket.waitForReadyRead(remaining())) return fail(socket.errorString(), true);
        const auto line = socket.readLine(32768);
        if (line.isEmpty()) return fail(QStringLiteral("HTTP 响应头不完整"), true);
        header += line;
    }
    const auto lines = header.split('\n');
    const int status = lines.first().split(' ').value(1).toInt();
    if (status < 200 || status >= 300)
        return fail(QStringLiteral("HTTP %1 · %2").arg(status).arg(QString::fromUtf8(target)), false, status);
    qint64 bytes = status == 204 ? 0 : -1;
    bool close = false;
    QByteArray range;
    for (const auto &line : lines) {
        const int sep = line.indexOf(':');
        if (sep < 0) continue;
        const auto key = line.left(sep).trimmed().toLower(), val = line.mid(sep+1).trimmed();
        if (key == "content-length") {
            bool ok = false;
            bytes = val.toLongLong(&ok);
            if (!ok || bytes < 0) return fail(QStringLiteral("Content-Length 无效"), false, status);
        } else if (key == "content-range") range = val;
        else if (key == "connection") close = val.toLower() == "close";
        else if (key == "transfer-encoding") return fail(QStringLiteral("记录服务需要固定长度响应"), false, status);
    }
    if (bytes < 0) return fail(QStringLiteral("HTTP 响应缺少 Content-Length"), false, status);
    Reply result{status, bytes, {}, {}, false};
    if (method == "HEAD") {
        if (close) socket.abort();
        return result;
    }
    qint64 skip = 0, take = bytes;
    if (status == 206) {
        bool ok = false;
        result.total = range.mid(range.indexOf('/')+1).toLongLong(&ok);
        if (!ok || offset < 0 || result.total <= offset || bytes != qMin(length, result.total-offset) ||
            range != "bytes " + QByteArray::number(offset) + "-" + QByteArray::number(offset+bytes-1) +
                     "/" + QByteArray::number(result.total))
            return fail(QStringLiteral("Content-Range 与请求不符"));
    } else if (offset >= 0) {
        // 200 from a server ignoring Range. Skip in bounded chunks, never buffer the entire segment.
        skip = qMin(offset, bytes);
        take = qMin(length, bytes-skip);
        close |= skip + take != bytes;
    }
    if (take > maxResponse) return fail(QStringLiteral("响应过大，请分段读取"));
    result.body.reserve(int(take));
    while (skip || take) {
        if (!remaining() || (!socket.bytesAvailable() && !socket.waitForReadyRead(remaining())))
            return fail(QStringLiteral("HTTP 数据中断或超时"));
        const auto chunk = socket.read(qMin<qint64>(skip ? skip : take, 256*1024));
        if (chunk.isEmpty()) return fail(QStringLiteral("HTTP 数据不完整"));
        if (skip) skip -= chunk.size();
        else {
            result.body += chunk;
            take -= chunk.size();
        }
    }
    if (close) socket.abort();
    return result;
}

QStringList HttpRangeRecordClient::listEntries(bool directories, QString *error) const
{
    const auto response = request("LIST", {});
    const auto entries = QJsonDocument::fromJson(response.body).object().value("entries");
    if (error) *error = !response.error.isEmpty() ? response.error :
                         entries.isArray() ? QString() : QStringLiteral("HTTP 记录列表格式无效");
    QStringList result;
    for (const auto &entry : entries.toArray()) {
        const auto obj = entry.toObject();
        const QString name = obj.value("name").toString();
        if (obj.value("isDir").toBool() == directories && !name.isEmpty() &&
            !name.contains('/') && safePath(name)) result.append(name);
    }
    std::sort(result.begin(), result.end());
    return result;
}

QStringList HttpRangeRecordClient::listRecords(QString *error) const
{
    QStringList ids;
    for (const auto &name : listEntries(true, error)) {
        const auto id = name.toULongLong();
        if (id && QString::number(id) == name) ids.append(name);
    }
    return ids;
}

bool HttpRangeRecordClient::exists(const QString &path) const { return fileSize(path) >= 0; }

qint64 HttpRangeRecordClient::fileSize(const QString &path) const
{
    auto r = request("HEAD", path);
    if (r.total >= 0) return r.total;
    if (r.networkError || r.status == 404 || r.status == 403 || r.status == 0)
        return -1;
    if (r.status == 405 || r.status == 501 || r.status == 200) {
        r = request("GET", path, 0, 1);
        return r.total;
    }
    return -1;
}

QByteArray HttpRangeRecordClient::readAll(const QString &path, QString *error) const
{
    const auto r = request("GET", path);
    if (error) *error = r.error;
    return r.body;
}

QByteArray HttpRangeRecordClient::readRange(const QString &path, qint64 offset, qint64 length,
                                            qint64 *total, QString *error) const
{
    if (total) *total = -1;
    if (offset < 0 || length <= 0 || length > maxResponse ||
        offset > std::numeric_limits<qint64>::max()-length) {
        if (error) *error = QStringLiteral("HTTP 读取范围无效");
        return {};
    }
    const auto r = request("GET", path, offset, length);
    if (total) *total = r.total;
    if (error) *error = r.error;
    return r.body;
}

bool HttpRangeRecordClient::putJson(const QString &path, const QByteArray &data, QString *error) const
{
    const auto r = request("PUT", path, -1, 0, data);
    if (error) *error = r.error;
    return r.status >= 200 && r.status < 300;
}
