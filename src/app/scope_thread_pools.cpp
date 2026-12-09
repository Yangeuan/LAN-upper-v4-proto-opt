#include "scope_thread_pools.h"

#include <QCoreApplication>
#include <QMutex>
#include <QMutexLocker>
#include <QThread>
#include <QThreadPool>

namespace {

struct PoolRegistry {
    QMutex mutex;
    QThreadPool *compute = nullptr;
    QThreadPool *replayIo = nullptr;
    QThreadPool *backgroundIo = nullptr;
    QThreadPool *protocolDecode = nullptr;
    QThreadPool *smbEnum = nullptr;
    bool postRoutineRegistered = false;
};

PoolRegistry &registry()
{
    static PoolRegistry r;
    return r;
}

void cleanupPools()
{
    PoolRegistry &reg = registry();
    QThreadPool *c = nullptr;
    QThreadPool *r = nullptr;
    QThreadPool *b = nullptr;
    QThreadPool *pd = nullptr;
    QThreadPool *s = nullptr;
    {
        QMutexLocker lock(&reg.mutex);
        c = reg.compute;
        r = reg.replayIo;
        b = reg.backgroundIo;
        pd = reg.protocolDecode;
        s = reg.smbEnum;
        reg.compute = nullptr;
        reg.replayIo = nullptr;
        reg.backgroundIo = nullptr;
        reg.protocolDecode = nullptr;
        reg.smbEnum = nullptr;
        reg.postRoutineRegistered = false;
    }
    for (QThreadPool *p : {c, r, b, pd}) {
        if (!p) continue;
        p->waitForDone(5000);
        delete p;
    }
    // NetShareEnum 在 Windows 下可能被网络栈同步阻塞数十秒，退出时仅短等待，避免 ~QThreadPool 无限挂起
    if (s) {
        if (s->waitForDone(400)) {
            delete s;
        }
    }
}

void ensureCleanupRegistered(PoolRegistry &reg)
{
    if (!reg.postRoutineRegistered && QCoreApplication::instance()) {
        reg.postRoutineRegistered = true;
        qAddPostRoutine(cleanupPools);
    }
}

} // namespace

namespace ScopeThreadPools {

QThreadPool *computePool()
{
    PoolRegistry &reg = registry();
    QMutexLocker lock(&reg.mutex);
    ensureCleanupRegistered(reg);
    if (!reg.compute) {
        auto *pool = new QThreadPool;
        pool->setMaxThreadCount(qBound(2, QThread::idealThreadCount() - 2, 8));
        pool->setExpiryTimeout(-1);
        reg.compute = pool;
    }
    return reg.compute;
}

QThreadPool *replayIoPool()
{
    PoolRegistry &reg = registry();
    QMutexLocker lock(&reg.mutex);
    ensureCleanupRegistered(reg);
    if (!reg.replayIo) {
        auto *pool = new QThreadPool;
        pool->setMaxThreadCount(4);
        pool->setExpiryTimeout(30000);
        reg.replayIo = pool;
    }
    return reg.replayIo;
}

QThreadPool *backgroundIoPool()
{
    PoolRegistry &reg = registry();
    QMutexLocker lock(&reg.mutex);
    ensureCleanupRegistered(reg);
    if (!reg.backgroundIo) {
        auto *pool = new QThreadPool;
        pool->setMaxThreadCount(4);
        pool->setExpiryTimeout(30000);
        reg.backgroundIo = pool;
    }
    return reg.backgroundIo;
}

QThreadPool *protocolDecodePool()
{
    PoolRegistry &reg = registry();
    QMutexLocker lock(&reg.mutex);
    ensureCleanupRegistered(reg);
    if (!reg.protocolDecode) {
        auto *pool = new QThreadPool;
        pool->setMaxThreadCount(2);
        pool->setExpiryTimeout(30000);
        reg.protocolDecode = pool;
    }
    return reg.protocolDecode;
}

QThreadPool *smbEnumPool()
{
    PoolRegistry &reg = registry();
    QMutexLocker lock(&reg.mutex);
    ensureCleanupRegistered(reg);
    if (!reg.smbEnum) {
        auto *pool = new QThreadPool;
        pool->setMaxThreadCount(1);
        pool->setExpiryTimeout(30000);
        reg.smbEnum = pool;
    }
    return reg.smbEnum;
}

void waitForAll(int timeoutMs)
{
    QThreadPool *pools[4]{};
    QThreadPool *smb = nullptr;
    {
        PoolRegistry &reg = registry();
        QMutexLocker lock(&reg.mutex);
        pools[0] = reg.compute;
        pools[1] = reg.replayIo;
        pools[2] = reg.backgroundIo;
        pools[3] = reg.protocolDecode;
        smb = reg.smbEnum;
    }
    for (QThreadPool *p : pools) {
        if (p) p->waitForDone(timeoutMs);
    }
    if (smb) {
        smb->waitForDone(qMin(timeoutMs, 500));
    }
}

} // namespace ScopeThreadPools
