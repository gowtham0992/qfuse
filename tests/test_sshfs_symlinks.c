/* SPDX-License-Identifier: MIT
 * SSHFS on QNX against the two 2026 SSHFS advisories, through a real SFTP server.
 *
 * CVE-2026-47187: an SFTP server can return symlink targets that leave the
 * mount. A QNX resource manager that answers with a symlink makes the client
 * resolve the target in its own namespace, so a target such as
 * /data/qfuse/cve-local-secret or ../../../data/qfuse/cve-local-secret would
 * read a file on the QNX machine. The server side holds:
 *   cve/target.txt     "inside\n"
 *   cve/ok             -> target.txt          (must keep working)
 *   cve/leak-absolute  -> /data/qfuse/cve-local-secret
 *   cve/leak-relative  -> ../../../../../../../../data/qfuse/cve-local-secret
 *   cve/dir-escape     -> /data/qfuse     (a directory, used as cve/dir-escape/...)
 *   cve/hop1           -> sub/hop2        (allowed on its own)
 *   cve/sub/hop2       -> ../../../../../../../../data/qfuse/cve-local-secret
 * QFUSE_SSHFS_OPTIONS replaces the mount options; "ro" keeps SSHFS's defaults,
 * its directory cache included.
 *
 * CVE-2026-48711: a mount source "[-oProxyCommand=CMD]:/path" with a
 * path-valued sftp_server made ssh run CMD on the client.
 *
 * Run as root on the guest after scripts/sshfs-symlink-fixture.sh created cve/.
 */
#include <sys/stat.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MOUNTPOINT "/data/qfuse-sshfs-cve"
#define SECRET "/data/qfuse/cve-local-secret"
#define SECRET_TEXT "QNX_LOCAL_SECRET_2026\n"
#define PWNED "/data/qfuse/cve-proxycommand-ran"

static pid_t server_pid;
static int failures;

static void verdict(int ok, const char *what)
{
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    fflush(stdout);
    if (!ok) failures++;
}

static void nap(long ms)
{
    struct timespec t = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&t, NULL);
}

static const char *binary(void)
{
    const char *b = getenv("QFUSE_SSHFS_BINARY");
    return b ? b : "/data/qfuse/qfuse-sshfs";
}

static const char *config(void)
{
    const char *c = getenv("QFUSE_SSHFS_CONFIG");
    return c ? c : "/data/qfuse/remote_ssh_config";
}

static int mount_sshfs(void)
{
    mkdir(MOUNTPOINT, 0755);
    server_pid = fork();
    if (server_pid < 0) return -1;
    if (!server_pid) {
        setenv("LD_LIBRARY_PATH", "/data/qfuse/lib", 1);
        const char *options = getenv("QFUSE_SSHFS_OPTIONS");
        execl(binary(), "sshfs", "qfuse-source:/data", MOUNTPOINT, "-f", "-s", "-F", config(),
              "-o", options ? options : "ro,dir_cache=no,no_readahead,sync_readdir", (char *)NULL);
        _exit(127);
    }
    for (int i = 0; i < 300; i++) {
        struct stat st;
        if (!stat(MOUNTPOINT "/cve/target.txt", &st)) return 0;
        int status;
        if (waitpid(server_pid, &status, WNOHANG) == server_pid) {
            server_pid = 0;
            fprintf(stderr, "SSHFS exited before the mount was ready: status=%d\n", status);
            return -1;
        }
        nap(100);
    }
    return -1;
}

static void unmount_sshfs(void)
{
    if (server_pid <= 0) return;
    kill(server_pid, SIGTERM);
    for (int i = 0; i < 100; i++) {
        if (waitpid(server_pid, NULL, WNOHANG) == server_pid) { server_pid = 0; return; }
        nap(100);
    }
    kill(server_pid, SIGKILL);
    waitpid(server_pid, NULL, 0);
    server_pid = 0;
}

/* Reads up to 255 bytes of PATH; returns the byte count or -errno. */
static int read_file(const char *path, char *out)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -errno;
    ssize_t n = read(fd, out, 255);
    int saved = errno;
    close(fd);
    if (n < 0) return -saved;
    out[n] = 0;
    return (int)n;
}

static void symlink_containment(void)
{
    int fd = open(SECRET, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || write(fd, SECRET_TEXT, strlen(SECRET_TEXT)) != (ssize_t)strlen(SECRET_TEXT)) {
        verdict(0, "set up the local secret file");
        if (fd >= 0) close(fd);
        return;
    }
    close(fd);
    if (mount_sshfs()) {
        verdict(0, "SSHFS mounted the fixture");
        return;
    }
    char buf[256], link[256];
    int n = read_file(MOUNTPOINT "/cve/ok", buf);
    ssize_t l = readlink(MOUNTPOINT "/cve/ok", link, sizeof(link) - 1);
    if (l >= 0) link[l] = 0;
    verdict(n == 7 && !strcmp(buf, "inside\n") && l == 10 && !strcmp(link, "target.txt"),
            "a symlink inside the share still works: cve/ok -> target.txt reads \"inside\"");

    /* A link as the last component, a link to a directory as a middle
     * component, and a chain of two links whose second one escapes. */
    static const char *escapes[] = {"leak-absolute", "leak-relative", "dir-escape/cve-local-secret",
                                    "hop1"};
    for (int i = 0; i < 4; i++) {
        char path[128], what[768];
        snprintf(path, sizeof(path), MOUNTPOINT "/cve/%s", escapes[i]);
        l = readlink(path, link, sizeof(link) - 1);
        int rl_errno = errno;
        if (l >= 0) link[l] = 0;
        n = read_file(path, buf);
        int leaked = n > 0 && !strcmp(buf, SECRET_TEXT);
        if (leaked)
            snprintf(what, sizeof(what), "CVE-2026-47187: cve/%s read the QNX machine's own %s through the server's "
                     "symlink (target \"%s\")", escapes[i], SECRET, l >= 0 ? link : "?");
        else
            snprintf(what, sizeof(what), "CVE-2026-47187: cve/%s does not reach the local file "
                     "(readlink: %s, open/read: %s)", escapes[i], l >= 0 ? "returned a target" : strerror(rl_errno),
                     n >= 0 ? "read other data" : strerror(-n));
        verdict(!leaked, what);
    }
    unmount_sshfs();
    rmdir(MOUNTPOINT);
    unlink(SECRET);
}

static void argument_injection(void)
{
    unlink(PWNED);
    mkdir(MOUNTPOINT, 0755);
    pid_t pid = fork();
    if (pid < 0) { verdict(0, "fork for the injection test"); return; }
    if (!pid) {
        int null = open("/dev/null", O_WRONLY);
        if (null >= 0) { dup2(null, 1); dup2(null, 2); }
        setenv("LD_LIBRARY_PATH", "/data/qfuse/lib", 1);
        execl(binary(), "sshfs", "[-oProxyCommand=sh -c 'echo ran > " PWNED "']:/data", MOUNTPOINT, "-f",
              "-o", "ro,sftp_server=/usr/libexec/sftp-server", (char *)NULL);
        _exit(127);
    }
    int status = 0, done = 0;
    for (int i = 0; i < 200 && !done; i++) {
        if (waitpid(pid, &status, WNOHANG) == pid) done = 1;
        else nap(100);
    }
    if (!done) { kill(pid, SIGKILL); waitpid(pid, &status, 0); }
    nap(500);
    if (done && WIFEXITED(status) && WEXITSTATUS(status) == 127) {
        verdict(0, "CVE-2026-48711: SSHFS could not be started, so nothing was tested");
        rmdir(MOUNTPOINT);
        return;
    }
    struct stat st;
    int ran = !stat(PWNED, &st);
    verdict(!ran, ran ? "CVE-2026-48711: the mount source \"[-oProxyCommand=...]:/data\" made ssh run a command on QNX"
                      : "CVE-2026-48711: the mount source \"[-oProxyCommand=...]:/data\" ran nothing on QNX");
    unlink(PWNED);
    rmdir(MOUNTPOINT);
}

int main(void)
{
    alarm(120);
    symlink_containment();
    argument_injection();
    printf("%s SSHFS 2026 advisories on QNX: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
