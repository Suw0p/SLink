/* 固定 Suw0p/libssh2 master 快照的小范围扩展，必须与上游源码同目标、同配置编译。
 * 不修改上游公开接口；静态完整数据包保证 EAGAIN 续调时指针和长度稳定。 */
#include "ssh/libssh2_extensions.h"

#include "libssh2_priv.h"
#include "sftp.h"
#include "transport.h"
#include <libssh2_sftp.h>

#if LIBSSH2_VERSION_NUM != 0x010B01 || !defined(SLINK_LIBSSH2_FORK_2310526)
#error "SLink local finalization ownership requires the audited Suw0p/libssh2 snapshot."
#endif

/* 当前快照中唯一设置 channel.close_cb 的原生实现；这是纯内存析构，
 * 不发协议包。不能把未知的未来 callback 当成同样安全的本地操作。 */
LIBSSH2_CHANNEL_CLOSE_FUNC(sftp_dtor);

static void release_sftp_buffer(LIBSSH2_SESSION* session, unsigned char** buffer) {
    if (*buffer) {
        unsigned char* owned = *buffer;
        *buffer = NULL;
        SSH2_FREE(session, owned);
    }
}

/* 仅在 SFTP 确定最终关闭/父连接已永久作废时回收私有拥有物，不发送 FXP_CLOSE，
 * 不生成 zombie，不再等待回复。channel/handle.sftp/rename_s/next_name 都是借用指针。
 * partial_packet/readdir_packet 和 SFTP 本体留给原始 close callback。 */
static void release_sftp_owned(LIBSSH2_SESSION* session, LIBSSH2_SFTP* sftp) {
    LIBSSH2_SFTP_HANDLE* handle;
    struct sftp_packet* packet;
    struct sftp_zombie_requests* zombie;
    while ((handle = ssh2_list_first(&sftp->sftp_handles)) != NULL) {
        struct sftp_pipeline_chunk* chunk;
        ssh2_list_remove(&handle->node);
        while ((chunk = ssh2_list_first(&handle->packet_list)) != NULL) {
            ssh2_list_remove(&chunk->node);
            /* chunk.packet 是本次分配内嵌的尾部，不能再单独 free。 */
            SSH2_FREE(session, chunk);
        }
        if (handle->handle_type == LIBSSH2_SFTP_HANDLE_FILE) {
            release_sftp_buffer(session, &handle->u.file.data);
        } else if (handle->handle_type == LIBSSH2_SFTP_HANDLE_DIR && handle->u.dir.names_left) {
            /* names_left==0 时 upstream 已 free，但 names_packet 可能仍是旧地址。 */
            SSH2_FREE(session, handle->u.dir.names_packet);
            handle->u.dir.names_packet = NULL;
        }
        release_sftp_buffer(session, &handle->close_packet);
        SSH2_FREE(session, handle);
    }
    while ((packet = ssh2_list_first(&sftp->packets)) != NULL) {
        ssh2_list_remove(&packet->node);
        SSH2_FREE(session, packet->data);
        SSH2_FREE(session, packet);
    }
    while ((zombie = ssh2_list_first(&sftp->zombie_requests)) != NULL) {
        ssh2_list_remove(&zombie->node);
        SSH2_FREE(session, zombie);
    }
    release_sftp_buffer(session, &sftp->open_packet);
    release_sftp_buffer(session, &sftp->fstat_packet);
    release_sftp_buffer(session, &sftp->unlink_packet);
    release_sftp_buffer(session, &sftp->rename_packet);
    sftp->rename_s = NULL; // 只是 rename_packet 内部游标。
    release_sftp_buffer(session, &sftp->posix_rename_packet);
    release_sftp_buffer(session, &sftp->fstatvfs_packet);
    release_sftp_buffer(session, &sftp->statvfs_packet);
    /* mkdir 的 short/hard 分支可能留下已 free 的旧指针，只在 created 时拥有它。 */
    if (sftp->mkdir_state == ssh2_NB_state_created)
        release_sftp_buffer(session, &sftp->mkdir_packet);
    sftp->mkdir_packet = NULL;
    release_sftp_buffer(session, &sftp->rmdir_packet);
    release_sftp_buffer(session, &sftp->stat_packet);
    release_sftp_buffer(session, &sftp->symlink_packet);
    release_sftp_buffer(session, &sftp->fsync_packet);
}

static LIBSSH2_CHANNEL_CLOSE_FUNC(sftp_local_dtor) {
    LIBSSH2_SFTP* sftp;
    /* upstream 正常关闭在调用这里之前已经设置 local.close，故不能用该位
       判定是否已析构。先摘除 callback/abstract，才允许回收真正的唯一 owner。 */
    channel->close_cb = NULL;
    sftp = (LIBSSH2_SFTP*)*channel_abstract;
    *channel_abstract = NULL;
    if (!sftp)
        return;
    if (session->sftpInit_sftp == sftp)
        session->sftpInit_sftp = NULL;
    release_sftp_owned(session, sftp);
    /* 原生析构只拥有 partial_packet/readdir_packet 及 SFTP 本体；用局部 owner
       传入，不把即将释放的地址重新挂回 channel。它不访问 local.close。 */
    {
        void* local = sftp;
        sftp_dtor(session, session_abstract, channel, &local);
    }
}

int slink_ssh_sftp_track(LIBSSH2_SFTP* sftp) {
    LIBSSH2_CHANNEL* channel;
    LIBSSH2_CHANNEL* member;
    LIBSSH2_SESSION* session;
    if (!sftp || !(channel = sftp->channel) || !(session = channel->session) ||
        channel->abstract != sftp || channel->local.close ||
        (channel->close_cb != sftp_dtor && channel->close_cb != sftp_local_dtor))
        return LIBSSH2_ERROR_BAD_USE;
    /* 只接受真实 session 管理的活 channel；不改写未完成 init 的临时对象。 */
    for (member = ssh2_list_first(&session->channels); member;
         member = ssh2_list_next(&member->node)) {
        if (member == channel) {
            channel->close_cb = sftp_local_dtor;
            return 0;
        }
    }
    return LIBSSH2_ERROR_BAD_USE;
}

int slink_ssh_keepalive_step(LIBSSH2_SESSION* session,
                             int* pending_want_reply,
                             int* seconds_to_next) {
    static const unsigned char no_reply[] = "\x50\x00\x00\x00\x15keepalive@libssh2.org\x00";
    static const unsigned char reply[] = "\x50\x00\x00\x00\x15keepalive@libssh2.org\x01";
    ssh2_time_t now;
    int result;
    int want_reply;
    const unsigned char* packet;
    if (!session || !pending_want_reply || *pending_want_reply < -1 || *pending_want_reply > 1)
        return LIBSSH2_ERROR_BAD_USE;
    now = ssh2_now();
    want_reply = session->keepalive_want_reply ? 1 : 0;
    if (*pending_want_reply >= 0) {
        /* 已经进入发送的包必须继续完成；时钟回退或间隔变化不能跳过它。 */
        if (*pending_want_reply != want_reply)
            return LIBSSH2_ERROR_BAD_USE;
    } else {
        if (!session->keepalive_interval) {
            if (seconds_to_next)
                *seconds_to_next = 0;
            return 0;
        }
        if (session->keepalive_last_sent + session->keepalive_interval > now) {
            if (seconds_to_next)
                *seconds_to_next = (int)SSH2_MIN(
                    ssh2_timediff_to_sec(session->keepalive_last_sent +
                                         session->keepalive_interval - now), INT_MAX);
            return 0;
        }
        *pending_want_reply = want_reply;
    }
    packet = *pending_want_reply ? reply : no_reply;
    result = ssh2_transport_send(session, packet, sizeof(no_reply) - 1, NULL, 0);
    if (result != 0) {
        if (seconds_to_next)
            *seconds_to_next = 0;
        /* 包未确认完成时绝不能假报成功；硬错误保留在途标记供父会话作废。 */
        return result;
    }
    *pending_want_reply = -1;
    session->keepalive_last_sent = ssh2_now();
    if (seconds_to_next)
        *seconds_to_next = (int)SSH2_MIN(
            ssh2_timediff_to_sec(session->keepalive_interval), INT_MAX);
    return 0;
}

int slink_ssh_session_destroy(LIBSSH2_SESSION* session) {
    LIBSSH2_CHANNEL* channel;
    /* 当前 SLink 只创建会话/直连转发，不创建远端监听器。未来若新增 listener，
       必须先扩展并验证其最终回收流程，不能绕过这个不变量。 */
    if (!session || ssh2_list_first(&session->listeners))
        return LIBSSH2_ERROR_BAD_USE;
    for (channel = ssh2_list_first(&session->channels); channel;
         channel = ssh2_list_next(&channel->node)) {
        if (channel->close_cb &&
            ((channel->close_cb != sftp_dtor && channel->close_cb != sftp_local_dtor) ||
             (!channel->local.close && !channel->abstract)))
            return LIBSSH2_ERROR_BAD_USE;
    }
    session->socket_state = SSH2_SOCKET_DISCONNECTED;
    libssh2_session_set_blocking(session, 0);
    for (channel = ssh2_list_first(&session->channels); channel;
         channel = ssh2_list_next(&channel->node)) {
        if (channel->close_cb) {
            /* local.close 在 upstream 调用 callback 前置位；remote.close 只说明
               收到了服务端关闭包，不能据此判定 SFTP 本地对象已经析构。 */
            const int alive = !channel->local.close;
            if (alive) {
                sftp_local_dtor(session, &session->abstract, channel, &channel->abstract);
            }
            channel->close_cb = NULL; // 兼容已执行但未摘除的旧版原始 callback。
            channel->abstract = NULL; // 原始 dtor 自己不会清除此悬空地址。
        }
    }
    if (session->sftpInit_sftp) {
        /* SFTP 初始化未完成时尚未安装 close_cb，原 session_free 只释放本体。 */
        LIBSSH2_SFTP* incomplete = session->sftpInit_sftp;
        session->sftpInit_sftp = NULL;
        release_sftp_owned(session, incomplete);
        release_sftp_buffer(session, &incomplete->partial_packet);
        release_sftp_buffer(session, &incomplete->readdir_packet);
        SSH2_FREE(session, incomplete);
    }
    return libssh2_session_free(session);
}
