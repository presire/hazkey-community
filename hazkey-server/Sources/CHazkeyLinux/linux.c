#define _GNU_SOURCE
#include "CHazkeyLinux.h"
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <ucontext.h>

extern char **environ;

/**
 * @brief 古いヘッダでも[pidfd]のシステムコール番号を数値で指定できる既知のABIだけを列挙する
 *
 * [SYS_pidfd_open]が未定義の場合は434、[SYS_pidfd_send_signal]が未定義の場合は424を使う
 * MIPSやx32など番号体系が異なるABIや、この条件で列挙しないABIでは数値による代替を行わない
 * 対応する[SYS_*]が未定義の場合は[errno]を[ENOSYS]に設定して-1を返し、別のシステムコールを誤って実行しない
 */
#if (defined(__x86_64__) && !defined(__ILP32__)) || defined(__i386__) || \
    defined(__aarch64__) || defined(__arm__) || defined(__riscv) || \
    defined(__powerpc64__) || defined(__s390x__) || defined(__loongarch__) || defined(__sparc__)
#define HAZKEY_GENERIC_PIDFD_SYSCALL_ABI 1
#endif

int hazkey_accept_cloexec(int fd) {
    return accept4(fd, NULL, NULL, SOCK_CLOEXEC);
}

int hazkey_pipe_cloexec(int fds[2]) {
    return pipe2(fds, O_CLOEXEC | O_NONBLOCK);
}

int hazkey_peer_uid(int fd, uid_t *uid) {
    struct ucred peer;
    socklen_t size = sizeof(peer);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) != 0) return -1;
    if (size != sizeof(peer)) { errno = EINVAL; return -1; }
    *uid = peer.uid;
    return 0;
}

int hazkey_pidfd_open(pid_t pid) {
#ifdef SYS_pidfd_open
    return syscall(SYS_pidfd_open, pid, 0);
#elif defined(HAZKEY_GENERIC_PIDFD_SYSCALL_ABI)
    return syscall(434, pid, 0);
#else
    errno = ENOSYS;
    return -1;
#endif
}

int hazkey_pidfd_send_signal(int fd, int signal) {
#ifdef SYS_pidfd_send_signal
    return syscall(SYS_pidfd_send_signal, fd, signal, NULL, 0);
#elif defined(HAZKEY_GENERIC_PIDFD_SYSCALL_ABI)
    return syscall(424, fd, signal, NULL, 0);
#else
    errno = ENOSYS;
    return -1;
#endif
}

int hazkey_spawn_probe(const char *path, char *const argv[], pid_t *pid) {
    posix_spawn_file_actions_t actions;
    int error = posix_spawn_file_actions_init(&actions);
    if (error != 0) return error;
    error = posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    if (error == 0) error = posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    if (error == 0) error = posix_spawn(pid, path, &actions, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&actions);
    return error;
}

int hazkey_wait_exit_code(int status) {
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

int hazkey_wait_signal(int status) {
    return WIFSIGNALED(status) ? WTERMSIG(status) : 0;
}

/* 内容を写したmemfdを作成し、縮小・拡大・書き込みを封印して返す
 * 封印後は他の記述子やパス (/proc/self/fd/N) から開いても内容を変更できないため、
 * 上限付きで読み込んだ内容を、URLから全体を読み直すライブラリへ安全に渡せる
 * 失敗時は-1を返し、errnoを保つ */
int hazkey_sealed_memfd(const char *name, const void *data, size_t length) {
    int fd = memfd_create(name, MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd < 0) {
        return -1;
    }
    const char *bytes = data;
    size_t offset = 0;
    while (offset < length) {
        ssize_t written = write(fd, bytes + offset, length - offset);
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written <= 0) {
            if (written == 0) {
                errno = EIO;
            }
            goto fail;
        }
        offset += (size_t)written;
    }
    if (fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL) != 0) {
        goto fail;
    }
    return fd;

fail: {
    int saved = errno;
    close(fd);
    errno = saved;
    return -1;
}
}

#ifndef PATH_MAX
#define HAZKEY_GPU_CRASH_PATH_LIMIT 4096
#else
#define HAZKEY_GPU_CRASH_PATH_LIMIT PATH_MAX
#endif

#define HAZKEY_GPU_CRASH_DEVICE_LIMIT 256
#define HAZKEY_GPU_CRASH_SIGNAL_COUNT 6
#define HAZKEY_GPU_CRASH_DEVICE_SLOT_COUNT 8

static const int gpu_crash_signals[HAZKEY_GPU_CRASH_SIGNAL_COUNT] = {
    SIGABRT, SIGSEGV, SIGILL, SIGBUS, SIGFPE, SIGTRAP,
};

struct gpu_crash_device_slot {
    size_t length;
    char name[HAZKEY_GPU_CRASH_DEVICE_LIMIT];
};

static struct sigaction gpu_crash_old_actions[HAZKEY_GPU_CRASH_SIGNAL_COUNT];
static struct sigaction gpu_crash_default_action;
static char gpu_crash_record_path[HAZKEY_GPU_CRASH_PATH_LIMIT];
static struct gpu_crash_device_slot gpu_crash_device_slots[HAZKEY_GPU_CRASH_DEVICE_SLOT_COUNT];
static int gpu_crash_device_slot_used[HAZKEY_GPU_CRASH_DEVICE_SLOT_COUNT] = {0};
static struct gpu_crash_device_slot gpu_crash_empty_slot;
static struct gpu_crash_device_slot *gpu_crash_active_device = NULL;
static int gpu_crash_record_claimed = 0;
static int gpu_crash_guard_depth = 0;
static int gpu_crash_guard_installed = 0;

/* sa_handlerとsa_sigactionは共用体のため、SIG_DFL / SIG_IGNの判定はSA_SIGINFOの有無と独立に行う */
static int gpu_crash_is_default_action(const struct sigaction *action) {
    return action->sa_handler == SIG_DFL;
}

static int gpu_crash_is_ignored_action(const struct sigaction *action) {
    return action->sa_handler == SIG_IGN;
}

/** @brief ガード区間内で受けた致命的シグナルを記録し、元の動作へ連鎖する
 *
 * async-signal-safeな関数だけを使い、記録はプロセスで最初の1回だけ行う
 * 元がカスタムhandlerなら、シグナルの種類を問わず元の情報のまま直接呼ぶ
 * 元が[SIG_DFL]なら[SIG_DFL]へ戻して再送出し、handlerから戻った時点で既定の動作になる
 *
 * @param sig 受信したシグナル番号
 * @param info シグナル情報
 * @param context シグナル受信時の実行コンテキスト
 */
static void hazkey_gpu_crash_handler(int sig, siginfo_t *info, void *context) {
    int saved_errno = errno;
    const struct gpu_crash_device_slot *slot =
        __atomic_load_n(&gpu_crash_active_device, __ATOMIC_ACQUIRE);
    if (slot != NULL &&
        __atomic_exchange_n(&gpu_crash_record_claimed, 1, __ATOMIC_ACQ_REL) == 0) {
        int fd = open(
            gpu_crash_record_path,
            O_WRONLY | O_CREAT | O_EXCL | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC,
            0600);
        if (fd >= 0) {
            size_t length = slot->length;
            size_t offset = 0;
            while (offset < length) {
                ssize_t written = write(fd, slot->name + offset, length - offset);
                if (written < 0) {
                    if (errno == EINTR) continue;
                    break;
                }
                if (written == 0) break;
                offset += (size_t)written;
            }
            close(fd);
        }
    }
    int index = -1;
    for (int i = 0; i < HAZKEY_GPU_CRASH_SIGNAL_COUNT; i++) {
        if (gpu_crash_signals[i] == sig) {
            index = i;
            break;
        }
    }
    if (index >= 0) {
        const struct sigaction *old = &gpu_crash_old_actions[index];
        if (!gpu_crash_is_default_action(old) && !gpu_crash_is_ignored_action(old)) {
            if (old->sa_flags & SA_RESETHAND) {
                sigaction(sig, &gpu_crash_default_action, NULL);
            }
            sigset_t mask;
            if (context != NULL) {
                sigorset(&mask, &((const ucontext_t *)context)->uc_sigmask, &old->sa_mask);
            } else {
                mask = old->sa_mask;
            }
            if (!(old->sa_flags & SA_NODEFER)) {
                sigaddset(&mask, sig);
            }
            sigset_t previous_mask;
            pthread_sigmask(SIG_SETMASK, &mask, &previous_mask);
            if (old->sa_flags & SA_SIGINFO) {
                old->sa_sigaction(sig, info, context);
            } else {
                old->sa_handler(sig);
            }
            pthread_sigmask(SIG_SETMASK, &previous_mask, NULL);
            errno = saved_errno;
            return;
        }
        /* 処理中のシグナルは保留され、handlerから戻った時点で既定の動作になる */
        sigaction(sig, &gpu_crash_default_action, NULL);
        raise(sig);
    }
    errno = saved_errno;
}

/** @brief GPU推論中の異常終了を記録するファイルのパスを設定し、致命的シグナルのハンドラを登録する
 *
 * 登録対象は[SIGABRT] [SIGSEGV] [SIGILL] [SIGBUS] [SIGFPE] [SIGTRAP]
 * 元の動作が[SIG_IGN]のシグナルは登録しない
 * 記録パスは最初の成功時に確定し、2回目以降の呼び出しはパスを変更せずに0を返す
 *
 * @param record_path 記録先ファイルのパス (NULL・空・長すぎるパスは拒否する)
 * @return 成功時は0、失敗時は-1を返し[errno]を設定する
 */
int hazkey_gpu_crash_guard_install(const char *record_path) {
    if (record_path == NULL || record_path[0] == '\0') {
        errno = EINVAL;
        return -1;
    }
    size_t length = 0;
    while (record_path[length] != '\0') {
        if (length + 1 >= sizeof(gpu_crash_record_path)) {
            errno = ENAMETOOLONG;
            return -1;
        }
        length++;
    }
    if (__atomic_load_n(&gpu_crash_guard_installed, __ATOMIC_ACQUIRE) != 0) {
        return 0;
    }
    memcpy(gpu_crash_record_path, record_path, length + 1);
    memset(&gpu_crash_default_action, 0, sizeof(gpu_crash_default_action));
    gpu_crash_default_action.sa_handler = SIG_DFL;
    sigemptyset(&gpu_crash_default_action.sa_mask);
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_sigaction = hazkey_gpu_crash_handler;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&action.sa_mask);
    for (int i = 0; i < HAZKEY_GPU_CRASH_SIGNAL_COUNT; i++) {
        sigaddset(&action.sa_mask, gpu_crash_signals[i]);
    }
    int registered[HAZKEY_GPU_CRASH_SIGNAL_COUNT] = {0};
    for (int i = 0; i < HAZKEY_GPU_CRASH_SIGNAL_COUNT; i++) {
        struct sigaction current;
        if (sigaction(gpu_crash_signals[i], NULL, &current) != 0) {
            goto fail;
        }
        if (gpu_crash_is_ignored_action(&current)) {
            continue;
        }
        /* 登録直後に届いたシグナルが未初期化の元の動作を読まないよう、先に保存する */
        gpu_crash_old_actions[i] = current;
        if (sigaction(gpu_crash_signals[i], &action, NULL) != 0) {
            goto fail;
        }
        registered[i] = 1;
    }
    __atomic_store_n(&gpu_crash_guard_installed, 1, __ATOMIC_RELEASE);
    return 0;

fail:
    {
        int saved_errno = errno;
        for (int j = 0; j < HAZKEY_GPU_CRASH_SIGNAL_COUNT; j++) {
            if (registered[j]) {
                sigaction(gpu_crash_signals[j], &gpu_crash_old_actions[j], NULL);
            }
        }
        errno = saved_errno;
        return -1;
    }
}

/** @brief クラッシュ記録の対象区間へ入る
 *
 * 深さが0から1へ変わるときだけ、未使用の静的スロットへデバイス名をコピーして公開する
 * 同じ名前のスロットがあれば再利用し、満杯なら空名のスロットを使う
 * 公開後のスロットの内容は書き換えない
 *
 * @param device_name 記録するデバイス名 (NULLは空文字列として扱う)
 */
void hazkey_gpu_crash_guard_enter(const char *device_name) {
    if (gpu_crash_guard_depth > 0) {
        gpu_crash_guard_depth++;
        return;
    }
    const char *name = device_name != NULL ? device_name : "";
    size_t length = 0;
    while (name[length] != '\0' && length + 1 < HAZKEY_GPU_CRASH_DEVICE_LIMIT) {
        length++;
    }
    struct gpu_crash_device_slot *slot = NULL;
    for (int i = 0; i < HAZKEY_GPU_CRASH_DEVICE_SLOT_COUNT; i++) {
        if (gpu_crash_device_slot_used[i] &&
            gpu_crash_device_slots[i].length == length &&
            memcmp(gpu_crash_device_slots[i].name, name, length) == 0) {
            slot = &gpu_crash_device_slots[i];
            break;
        }
    }
    if (slot == NULL) {
        for (int i = 0; i < HAZKEY_GPU_CRASH_DEVICE_SLOT_COUNT; i++) {
            if (gpu_crash_device_slot_used[i]) continue;
            slot = &gpu_crash_device_slots[i];
            memcpy(slot->name, name, length);
            slot->name[length] = '\0';
            slot->length = length;
            gpu_crash_device_slot_used[i] = 1;
            break;
        }
    }
    if (slot == NULL) {
        slot = &gpu_crash_empty_slot;
    }
    __atomic_store_n(&gpu_crash_active_device, slot, __ATOMIC_RELEASE);
    gpu_crash_guard_depth = 1;
}

/** @brief クラッシュ記録の対象区間から出る
 *
 * 深さを1減らし、0になったら公開中のデバイス名をNULLにする
 * 深さは0未満にしない
 */
void hazkey_gpu_crash_guard_leave(void) {
    if (gpu_crash_guard_depth <= 0) {
        return;
    }
    gpu_crash_guard_depth--;
    if (gpu_crash_guard_depth == 0) {
        __atomic_store_n(&gpu_crash_active_device, NULL, __ATOMIC_RELEASE);
    }
}
