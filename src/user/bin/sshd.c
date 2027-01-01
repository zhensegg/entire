#include "abi/stack.h"
#include "lib/crypto.h"
#include "lib/format.h"
#include "lib/lib.h"
#include "lib/syscall_raw.h"
#include <wolfssh/ssh.h>
#include <wolfssh/error.h>

#define SSH_UID 65530
#define KEY_TYPE "ecdsa-sha2-nistp256"
static byte authorized[512];
static unsigned authorized_size;

struct peer {
    int fd;
    uint64_t deadline;
    int channel_opened;
};

static uint64_t now(void) { return raw_syscall0(SYS_MONOTONIC_MS); }

// Credentials live in root-controlled /etc. The host key is readable
// only by the daemon UID or by its dedicated group.
static int load(const char* path, byte* buf, unsigned capacity, int secret) {
    struct fs_stat st;
    if (stat(path, &st) || (st.mode != 0100400 && st.mode != 0100440 && st.mode != 0100644)
        || !st.size || st.size > capacity) return -1;
    if (secret) {
        if (!((st.uid == SSH_UID && st.mode == 0100400) ||
              (!st.uid && st.gid == SSH_UID && st.mode == 0100440))) return -1;
    } else if (st.uid) return -1;
    int fd = open(path);
    if (fd < 0) return -1;
    int n = read(fd, (char*)buf, st.size);
    close(fd);
    return n == (int)st.size ? n : -1;
}

static int auth_types(WOLFSSH* ssh, void* context) {
    (void)ssh; (void)context;
    return WOLFSSH_USERAUTH_PUBLICKEY;
}

static int authorize(byte method, WS_UserAuthData* data, void* context) {
    (void)context;
    if (method != WOLFSSH_USERAUTH_PUBLICKEY || data->usernameSz != 8 ||
        memcmp(data->username, "operator", 8)) return WOLFSSH_USERAUTH_FAILURE;
    const WS_UserAuthData_PublicKey* key = &data->sf.publicKey;
    if (key->isCert || key->publicKeyTypeSz != sizeof(KEY_TYPE)-1 ||
        memcmp(key->publicKeyType, KEY_TYPE, sizeof(KEY_TYPE)-1) ||
        key->publicKeySz != authorized_size ||
        wolfSSH_ConstantCompare(key->publicKey, authorized, authorized_size))
        return WOLFSSH_USERAUTH_FAILURE;
    // wolfSSH checks the signature after this authorization callback.
    return WOLFSSH_USERAUTH_SUCCESS;
}

static int open_channel(WOLFSSH_CHANNEL* channel, void* context) {
    struct peer* peer = context;
    const char* type = wolfSSH_ChannelGetType(channel);
    if (!type || strcmp(type, "session") || peer->channel_opened) return WS_ERROR;
    peer->channel_opened = 1;
    return WS_SUCCESS;
}

static int channel_request(WOLFSSH_CHANNEL* channel, const byte* type, word32 length,
                           const byte* data, word32 size, int reply, void* context) {
    (void)channel; (void)data; (void)size; (void)reply; (void)context;
    if ((length == 5 && !memcmp(type, "shell", 5)) ||
        (length == 4 && !memcmp(type, "exec", 4))) return WOLFSSH_REQ_UNHANDLED;
    return WOLFSSH_REQ_REJECT;
}

static int transfer(struct peer* peer, void* data, unsigned size, int sending) {
    if (size > 8192) size = 8192;
    while (now() < peer->deadline) {
        int n = sending ? tcp_try_write(peer->fd, data, size) :
                          tcp_try_read(peer->fd, data, size);
        if (n > 0) return n;
        if (n != TCP_PENDING || (!sending && service_stopping())) return WS_CBIO_ERR_CONN_CLOSE;
        sleep(10);
    }
    return WS_CBIO_ERR_TIMEOUT;
}

static int receive(WOLFSSH* ssh, void* data, word32 size, void* ctx) {
    (void)ssh;
    return transfer(ctx, data, size, 0);
}

static int transmit(WOLFSSH* ssh, void* data, word32 size, void* ctx) {
    (void)ssh;
    return transfer(ctx, data, size, 1);
}

static int send_text(WOLFSSH* ssh, const char* text) {
    unsigned length = strlen(text);
    while (length) {
        int n = wolfSSH_ChannelSend(wolfSSH_ChannelNext(ssh, NULL), (const byte*)text, length);
        if (n <= 0) return -1;
        text += n;
        length -= n;
    }
    return 0;
}

static int run(WOLFSSH* ssh, const char* command, unsigned length) {
    static const char* const states[] = {
        "stopped", "blocked", "starting", "running", "stopping", "backoff", "failed", "done"
    };
    if (length < 8 || length >= 64 || memchr(command, 0, length) ||
        memcmp(command, "svc ", 4)) goto usage;
    char line[64];
    memcpy(line, command + 4, length-4);
    line[length-4] = 0;
    char* name = strchr(line, ' ');
    if (name) {
        *name++ = 0;
        unsigned n = strlen(name);
        if (!n || n >= SERVICE_NAME_SIZE) goto usage;
        for (unsigned i = 0; i < n; i++) {
            char c = name[i];
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_'))
                goto usage;
        }
    }
    if ((!name && !strcmp(line, "list")) || (name && !strcmp(line, "status"))) {
        for (unsigned i = 0; i < SERVICE_MAX; i++) {
            struct service_info info;
            if (service_info(i, &info) != 1) break;
            if (name && strcmp(name, info.name)) continue;
            char output[112];
            snprintf(output, sizeof(output), "%s %s pid=%d exit=%d\n",
                     info.name, states[info.state], info.pid, info.status);
            if (send_text(ssh, output)) return 1;
            if (name) return 0;
        }
        if (!name) return 0;
    } else if (name) {
        int op = !strcmp(line, "start") ? SERVICE_START : !strcmp(line, "stop") ? SERVICE_STOP :
                 !strcmp(line, "restart") ? SERVICE_RESTART : -1;
        if (op < 0) goto usage;
        if (!service_control(name, op)) return send_text(ssh, "accepted\n") != 0;
    } else goto usage;
    send_text(ssh, "service unavailable\n");
    return 1;
usage:
    send_text(ssh, "Use svc list or svc status/start/stop/restart NAME\n");
    return 2;
}

static int shell(WOLFSSH* ssh) {
    char line[64];
    unsigned used = 0;
    if (send_text(ssh, "Entire service console\n> ")) return 1;
    while (!service_stopping()) {
        byte ch;
        int n = wolfSSH_stream_read(ssh, &ch, 1);
        if (n <= 0) break;
        if (ch == '\r') continue;
        if (ch == '\n') {
            if (used == 4 && !memcmp(line, "exit", 4)) return 0;
            run(ssh, line, used);
            used = 0;
            if (send_text(ssh, "> ")) return 1;
        } else if (ch < 32 || ch >= 127 || used == sizeof(line)) return 2;
        else line[used++] = ch;
    }
    return 0;
}

static void serve(WOLFSSH_CTX* ctx, int fd) {
    struct peer peer = { .fd = fd, .deadline = now() + 15000 };
    WOLFSSH* ssh = wolfSSH_new(ctx);
    if (!ssh) return;
    wolfSSH_SetChannelOpenCtx(ssh, &peer);
    wolfSSH_SetIOReadCtx(ssh, &peer);
    wolfSSH_SetIOWriteCtx(ssh, &peer);
    if (wolfSSH_accept(ssh) == WS_SUCCESS) {
        peer.deadline = now() + 60000;
        WS_SessionType type = wolfSSH_GetSessionType(ssh);
        int status = 2;
        if (type == WOLFSSH_SESSION_EXEC) {
            const char* command = wolfSSH_GetSessionCommand(ssh);
            if (command) status = run(ssh, command, wolfSSH_GetSessionCommandSz(ssh));
        } else if (type == WOLFSSH_SESSION_SHELL) status = shell(ssh);
        peer.deadline = now() + 1000;
        wolfSSH_stream_exit(ssh, status);
    }
    wolfSSH_free(ssh);
}

int main(void) {
    if (getuid() != SSH_UID || geteuid() != SSH_UID || getgid() != SSH_UID) return 1;
    struct service_info check;
    struct fs_stat etc;
    if (service_info(0, &check) < 0 || stat("/etc", &etc) ||
        etc.uid || (etc.mode & 0170022) != 0040000) return 1;
    byte host_key[1024];
    int key_length = load("/etc/ssh-host.der", host_key, sizeof(host_key), 1);
    int pub_length = load("/etc/ssh-operator.pub", authorized, sizeof(authorized), 0);
    int init = wolfSSH_Init();
    if (key_length < 0 || pub_length < 0 || init != WS_SUCCESS) {
        secure_clear(host_key, sizeof(host_key));
        char message[100];
        snprintf(message, sizeof(message), "sshd: credentials unavailable (host=%d operator=%d init=%d)\n",
                 key_length >= 0, pub_length >= 0, init);
        print(message);
        return 2;
    }
    authorized_size = pub_length;
    WOLFSSH_CTX* ctx = wolfSSH_CTX_new(WOLFSSH_ENDPOINT_SERVER, NULL);
    int rc = ctx ? wolfSSH_CTX_UsePrivateKey_buffer(ctx, host_key, key_length, WOLFSSH_FORMAT_ASN1) : -1;
    secure_clear(host_key, sizeof(host_key));
    const char* stage = "host key";
    if (!rc) { stage = "host algorithm"; rc = wolfSSH_CTX_SetAlgoListKey(ctx, KEY_TYPE); }
    if (!rc) { stage = "user algorithm"; rc = wolfSSH_CTX_SetAlgoListKeyAccepted(ctx, KEY_TYPE); }
    if (!rc) { stage = "key exchange"; rc = wolfSSH_CTX_SetAlgoListKex(ctx, "ecdh-sha2-nistp256"); }
    if (!rc) { stage = "cipher"; rc = wolfSSH_CTX_SetAlgoListCipher(ctx, "aes128-gcm@openssh.com"); }
    if (rc) {
        char message[100];
        snprintf(message, sizeof(message), "sshd: %s initialization failed (%d)\n", stage, rc);
        print(message);
        return 2;
    }
    wolfSSH_CTX_SetChannelOpenCb(ctx, open_channel);
    wolfSSH_CTX_SetChannelReqAnyCb(ctx, channel_request);
    wolfSSH_SetUserAuth(ctx, authorize);
    wolfSSH_SetUserAuthTypes(ctx, auth_types);
    wolfSSH_SetIORecv(ctx, receive);
    wolfSSH_SetIOSend(ctx, transmit);
    static const char command[] = "listen 8022 8";
    int listener = open("/net/tcp/ctl");
    if (listener < 0 || write(listener, command, sizeof(command)-1) != sizeof(command)-1 ||
        service_ready()) return 3;
    print("sshd: ready port=8022\n");
    while (!service_stopping()) {
        int fd = tcp_try_accept(listener);
        if (fd >= 0) {
            serve(ctx, fd);
            close(fd);
        } else sleep(10);
    }
    close(listener);
    wolfSSH_CTX_free(ctx);
    wolfSSH_Cleanup();
    return 0;
}
