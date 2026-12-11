#ifndef SLINK_SSH_LIBSSH2_EXTENSIONS_H
#define SLINK_SSH_LIBSSH2_EXTENSIONS_H

#include <libssh2.h>
#include <libssh2_sftp.h>

#ifdef __cplusplus
extern "C"
{
#endif

    /* 仅用于已经永久作废、没有并发调用且不含远程监听器的父会话最终销毁。
     * 成功返回 0 后 session 已释放，所有 channel/session 指针均不得再访问。
     * 前置条件不满足时返回 BAD_USE，不释放；这不是可选功能超时的在线恢复接口。
     * 仅调用本固定版本已审计的 SFTP 本地析构；未知 callback 会被拒绝。
     * 活 SFTP handle/请求缓存与尚未完成的初始化也随父会话作废，不发送关闭协议。
     * 私有结构只在与固定版本 libssh2 同目标编译的 C 实现中访问。 */
    int slink_ssh_session_destroy(LIBSSH2_SESSION *session);

    /* 成功 sftp_init 后、向应用发布适配器前登记，必须在所属 Reactor 独占调用。
     * 以已审计的纯本地 callback 补齐原生关闭时遗漏的活 handle/请求缓存回收。
     * 无分配、无网络且幂等；成功为 0，BAD_USE 时不改变或释放任何对象。
     * 登记失败不得发布适配器或继续使用父会话，应走父会话永久作废流程。
     * SFTP 关闭后所有原生 SFTP/handle 指针均失效，不能重复 shutdown/close。 */
    int slink_ssh_sftp_track(LIBSSH2_SFTP *sftp);

    /* 所属 Reactor 的会话级发送调度器独占调用；开始时不能有其他在途发送。
     * pending_want_reply 初值为 -1，0/1 表示原始保活包尚未完成。
     * EAGAIN 必须重试同一操作，不更新发送时间；在途时不得更改 want_reply。
     * 返回 0 才结束此步（也可能尚未到保活时间），成功发送后状态回到 -1。
     * 硬错误后不得继续复用父会话。seconds_to_next 可空；EAGAIN 时输出 0。
     * 只拥有原生不透明 session，不暴露或依赖应用侧的私有结构布局。 */
    int slink_ssh_keepalive_step(LIBSSH2_SESSION *session, int *pending_want_reply, int *seconds_to_next);

#ifdef __cplusplus
}
#endif

#endif
