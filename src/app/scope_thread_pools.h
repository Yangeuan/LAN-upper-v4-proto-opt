#ifndef SCOPE_THREAD_POOLS_H
#define SCOPE_THREAD_POOLS_H

class QThreadPool;

namespace ScopeThreadPools {

/**
 * @brief 低延迟交互计算线程池（波形测量、当前视窗协议解码等）。
 */
QThreadPool *computePool();

/**
 * @brief 回放窗口读取与记录浏览 I/O 线程池（与慢速后台任务隔离）。
 */
QThreadPool *replayIoPool();

/**
 * @brief 慢速或可阻塞的后台 I/O 与长计算线程池（容量轮询、下载、导出、轮次预取）。
 */
QThreadPool *backgroundIoPool();

/**
 * @brief 专用长记录后台协议解码线程池（与轮次预取/下载/前台交互隔离）。
 */
QThreadPool *protocolDecodePool();

/**
 * @brief 专用 Windows SMB 共享枚举隔离线程池（防止无超时的 NetShareEnum 阻塞公共后台池或退出）。
 */
QThreadPool *smbEnumPool();

/**
 * @brief 在退出或测试收尾时等待所有隔离池完成当前任务。
 */
void waitForAll(int timeoutMs = 5000);

} // namespace ScopeThreadPools

#endif // SCOPE_THREAD_POOLS_H
