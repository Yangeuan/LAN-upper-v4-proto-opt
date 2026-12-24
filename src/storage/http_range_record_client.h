#pragma once

#include <QUrl>
#include <QStringList>

// Immutable endpoint. Each calling thread owns its own blocking keep-alive connection.
class HttpRangeRecordClient {
public:
    explicit HttpRangeRecordClient(const QString &root);
    static QUrl parseHttpRootUrl(const QString &root);
    static bool isHttp(const QString &path);
    QString fileUrl(const QString &relative = {}) const;
    QStringList listRecords(QString *error = nullptr) const;
    QStringList listEntries(bool directories, QString *error = nullptr) const;
    bool exists(const QString &relative) const;
    qint64 fileSize(const QString &relative) const;
    QByteArray readAll(const QString &relative, QString *error = nullptr) const;
    QByteArray readRange(const QString &relative, qint64 offset, qint64 length,
                         qint64 *total = nullptr, QString *error = nullptr) const;
    bool putJson(const QString &relative, const QByteArray &data, QString *error = nullptr) const;
private:
    QUrl m_origin;
    QString m_base;
    struct Reply {
        int status = 0;
        qint64 total = -1;
        QByteArray body;
        QString error;
        bool networkError = false;
    };
    Reply request(const QByteArray &method, const QString &relative, qint64 offset = -1,
                  qint64 length = 0, const QByteArray &data = {}) const;
};
