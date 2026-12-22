// kyty-zswap-lease: unprivileged client and lightweight launcher supervisor for per-game
// zswap shrinker leases. Shared by GUI handoff, direct launch, and Steam launch paths via
// selector-relocated.sh.
//
// Modes:
//   kyty-zswap-lease --status [--policy auto|enabled|disabled] [--title TITLE_ID] [--socket PATH]
//     Prints a JSON status line for UI and doctor.py without mutating sysfs.
//   kyty-zswap-lease --policy auto|enabled|disabled [--title TITLE_ID] [--socket PATH] [--dry-run] -- CMD [ARGS...]
//     Acquires the lease (if policy resolves to Y/N and helper is available), runs CMD as a child
//     with FD_CLOEXEC on the lease socket, forwards SIGTERM/SIGINT/SIGHUP, and releases/restores
//     on normal exit, crash, or failed exec. If the helper or zswap is unavailable, logs clearly
//     and execs CMD directly without blocking launch.
//
// Build: cc -O2 -Wall -Wextra -Werror -o kyty-zswap-lease kyty-zswap-lease.c

#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#define DEFAULT_SOCKET "/run/kyty-zswap-helper/control.sock"
#define DEFAULT_SYSFS_SHRINKER "/sys/module/zswap/parameters/shrinker_enabled"
#define DEFAULT_SYSFS_ENABLED "/sys/module/zswap/parameters/enabled"

static volatile pid_t g_child_pid = -1;

static void ForwardSignal(int sig) {
	pid_t p = g_child_pid;
	if (p > 0) {
		kill(p, sig);
	}
}

static int ReadSysfsChar(const char* path, char* out) {
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		*out = '?';
		return -errno;
	}
	char    buf[32];
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0) {
		*out = '?';
		return -EIO;
	}
	buf[n] = '\0';
	for (ssize_t i = 0; i < n; i++) {
		if (buf[i] == 'Y' || buf[i] == 'y' || buf[i] == '1') {
			*out = 'Y';
			return 0;
		}
		if (buf[i] == 'N' || buf[i] == 'n' || buf[i] == '0') {
			*out = 'N';
			return 0;
		}
	}
	*out = '?';
	return -EINVAL;
}

// Single source of truth for Auto policy resolution:
//   PPSA26344 (Ghost of Yotei) -> 'Y'
//   PPSA01341, PPSA01342 (Demon's Souls, provisional) -> 'Y'
//   PPSA03671 (Marvel's Wolverine, provisional) -> 'Y': 52-90 MiB of RAM left with HelixSR at 4K (2026-12-22)
//   PPSA38500 (GTA VI) -> 'N'
//   Other / unknown -> 'U' (unchanged)
static char ResolvePolicy(const char* policy, const char* title, bool* provisional_out) {
	if (provisional_out) *provisional_out = false;
	if (strcmp(policy, "enabled") == 0) return 'Y';
	if (strcmp(policy, "disabled") == 0) return 'N';
	// Default: auto
	if (title != NULL) {
		if (strcmp(title, "PPSA26344") == 0) return 'Y';
		if (strcmp(title, "PPSA01341") == 0 || strcmp(title, "PPSA01342") == 0 || strcmp(title, "PPSA03671") == 0) {
			if (provisional_out) *provisional_out = true;
			return 'Y';
		}
		if (strcmp(title, "PPSA38500") == 0) return 'N';
	}
	return 'U';
}

static const char* DesiredLabel(char d) {
	switch (d) {
		case 'Y': return "enabled";
		case 'N': return "disabled";
		default: return "unchanged";
	}
}

static void SanitizeTitle(const char* in, char* out, size_t cap) {
	size_t j = 0;
	if (in != NULL) {
		for (size_t i = 0; in[i] != '\0' && j + 1 < cap && j < 32; i++) {
			if (isalnum((unsigned char)in[i]) || in[i] == '_' || in[i] == '-') {
				out[j++] = in[i];
			}
		}
	}
	if (j == 0) {
		snprintf(out, cap, "unknown");
	} else {
		out[j] = '\0';
	}
}

static int ConnectHelper(const char* sock_path, int* err_out) {
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		if (err_out) *err_out = errno;
		return -1;
	}
	struct timeval tv = {2, 0};
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	struct sockaddr_un addr;
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	if (strlen(sock_path) >= sizeof(addr.sun_path)) {
		close(fd);
		if (err_out) *err_out = ENAMETOOLONG;
		return -1;
	}
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
	if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
		int e = errno;
		close(fd);
		if (err_out) *err_out = e;
		return -1;
	}
	return fd;
}

static int ExchangeLine(int fd, const char* req, char* rep, size_t cap) {
	size_t len = strlen(req);
	size_t off = 0;
	while (off < len) {
		ssize_t w = send(fd, req + off, len - off, MSG_NOSIGNAL);
		if (w < 0) {
			if (errno == EINTR) continue;
			return -errno;
		}
		off += (size_t)w;
	}
	size_t n = 0;
	while (n + 1 < cap) {
		char    c = 0;
		ssize_t r = recv(fd, &c, 1, 0);
		if (r == 0) break;
		if (r < 0) {
			if (errno == EINTR) continue;
			return -errno;
		}
		if (c == '\n') break;
		if (c != '\r') rep[n++] = c;
	}
	rep[n] = '\0';
	return (int)n;
}

static const char* ConnectErrorReason(int err) {
	if (err == ENOENT || err == ECONNREFUSED) return "helper_not_installed";
	if (err == EACCES || err == EPERM) return "helper_permission_denied";
	return "helper_unreachable";
}

static int PrintStatus(const char* policy, const char* title, const char* sock_path,
                       const char* sysfs_en, const char* sysfs_sh) {
	bool prov = false;
	char des  = ResolvePolicy(policy, title, &prov);
	char en = '?', sh = '?';
	int  rc_en = ReadSysfsChar(sysfs_en, &en);
	int  rc_sh = ReadSysfsChar(sysfs_sh, &sh);
	int  conn_err = 0;
	int  fd       = ConnectHelper(sock_path, &conn_err);
	char helper_json[512] = "null";
	bool helper_ok = false;
	const char* helper_status = "ready";

	if (fd >= 0) {
		int n = ExchangeLine(fd, "STATUS\n", helper_json, sizeof(helper_json));
		close(fd);
		if (n > 0 && helper_json[0] == '{') {
			helper_ok = true;
		} else {
			snprintf(helper_json, sizeof(helper_json), "null");
			helper_status = "helper_protocol_error";
		}
	} else {
		helper_status = ConnectErrorReason(conn_err);
	}

	const char* kernel_status = "ok";
	if (rc_sh == -ENOENT) kernel_status = "unsupported_kernel";
	else if (rc_sh != 0) kernel_status = "sysfs_unreadable";
	else if (rc_en == 0 && en == 'N') kernel_status = "zswap_disabled";

	char safe_title[40];
	SanitizeTitle(title, safe_title, sizeof(safe_title));

	printf("{\"policy\":\"%s\",\"title\":\"%s\",\"desired\":\"%s\",\"provisional\":%s,"
	       "\"kernel_status\":\"%s\",\"host_zswap_enabled\":\"%c\",\"host_shrinker\":\"%c\","
	       "\"helper_connected\":%s,\"helper_status\":\"%s\",\"helper\":%s}\n",
	       policy, safe_title, DesiredLabel(des), prov ? "true" : "false",
	       kernel_status, en, sh, helper_ok ? "true" : "false", helper_status, helper_json);
	return 0;
}

int main(int argc, char** argv) {
	const char* policy    = "auto";
	const char* title     = "";
	const char* sock_path = getenv("KYTYPS5_ZSWAP_SOCK");
	const char* sysfs_en  = getenv("KYTYPS5_ZSWAP_SYSFS_ENABLED");
	const char* sysfs_sh  = getenv("KYTYPS5_ZSWAP_SYSFS_SHRINKER");
	if (!sock_path || !*sock_path) sock_path = DEFAULT_SOCKET;
	if (!sysfs_en || !*sysfs_en) sysfs_en = DEFAULT_SYSFS_ENABLED;
	if (!sysfs_sh || !*sysfs_sh) sysfs_sh = DEFAULT_SYSFS_SHRINKER;

	bool status_mode = false;
	bool dry_run     = false;
	int  cmd_idx     = -1;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--") == 0) {
			cmd_idx = i + 1;
			break;
		} else if (strcmp(argv[i], "--status") == 0) {
			status_mode = true;
		} else if (strcmp(argv[i], "--dry-run") == 0) {
			dry_run = true;
		} else if (strcmp(argv[i], "--policy") == 0 && i + 1 < argc) {
			policy = argv[++i];
		} else if (strcmp(argv[i], "--title") == 0 && i + 1 < argc) {
			title = argv[++i];
		} else if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) {
			sock_path = argv[++i];
		} else {
			fprintf(stderr, "kyty-zswap-lease: unknown argument: %s\n", argv[i]);
			return 2;
		}
	}

	if (strcmp(policy, "auto") != 0 && strcmp(policy, "enabled") != 0 && strcmp(policy, "disabled") != 0) {
		fprintf(stderr, "[Kyty launcher] zswap shrinker: invalid policy '%s'; falling back to auto\n", policy);
		policy = "auto";
	}

	if (status_mode) {
		return PrintStatus(policy, title, sock_path, sysfs_en, sysfs_sh);
	}

	bool prov = false;
	char des  = ResolvePolicy(policy, title, &prov);
	char safe_title[40];
	SanitizeTitle(title, safe_title, sizeof(safe_title));

	if (dry_run) {
		char en = '?', sh = '?';
		ReadSysfsChar(sysfs_en, &en);
		ReadSysfsChar(sysfs_sh, &sh);
		printf("Zswap shrinker: policy=%s title=%s resolved=%s%s host_zswap=%c host_shrinker=%c\n",
		       policy, safe_title, DesiredLabel(des), prov ? " (provisional)" : "", en, sh);
		return 0;
	}

	if (cmd_idx < 0 || cmd_idx >= argc) {
		fprintf(stderr, "kyty-zswap-lease: missing command after --\n");
		return 2;
	}

	char en = '?', sh = '?';
	int  rc_en = ReadSysfsChar(sysfs_en, &en);
	int  rc_sh = ReadSysfsChar(sysfs_sh, &sh);

	if (des == 'U') {
		fprintf(stderr, "[Kyty launcher] zswap shrinker: policy=%s title=%s effective=unchanged (host_zswap=%c host_shrinker=%c)\n",
		        policy, safe_title, en, sh);
		execvp(argv[cmd_idx], &argv[cmd_idx]);
		fprintf(stderr, "[Kyty launcher] zswap shrinker: exec %s failed: %s\n", argv[cmd_idx], strerror(errno));
		return 127;
	}

	if (rc_sh == -ENOENT) {
		fprintf(stderr, "[Kyty launcher] zswap shrinker: policy=%s title=%s desired=%s effective=unavailable (kernel lacks shrinker_enabled)\n",
		        policy, safe_title, DesiredLabel(des));
		execvp(argv[cmd_idx], &argv[cmd_idx]);
		fprintf(stderr, "[Kyty launcher] zswap shrinker: exec %s failed: %s\n", argv[cmd_idx], strerror(errno));
		return 127;
	}
	if (rc_en == 0 && en == 'N') {
		fprintf(stderr, "[Kyty launcher] zswap shrinker: policy=%s title=%s desired=%s effective=unavailable (host zswap disabled)\n",
		        policy, safe_title, DesiredLabel(des));
		execvp(argv[cmd_idx], &argv[cmd_idx]);
		fprintf(stderr, "[Kyty launcher] zswap shrinker: exec %s failed: %s\n", argv[cmd_idx], strerror(errno));
		return 127;
	}

	int conn_err = 0;
	int fd       = ConnectHelper(sock_path, &conn_err);
	if (fd < 0) {
		const char* reason = ConnectErrorReason(conn_err);
		fprintf(stderr,
		        "[Kyty launcher] zswap shrinker: policy=%s title=%s desired=%s effective=%c status=%s (host unchanged; opt-in with --install-zswap-helper)\n",
		        policy, safe_title, DesiredLabel(des), sh, reason);
		if (des == 'Y' && sh == 'N') {
			fprintf(stderr,
			        "[Kyty launcher] Warning: %s benefits from zswap shrinker=Y on 16 GB BC-250 to avoid Helix/FrameGen OOM; install helper with AppRun --install-zswap-helper.\n",
			        safe_title);
		}
		execvp(argv[cmd_idx], &argv[cmd_idx]);
		fprintf(stderr, "[Kyty launcher] zswap shrinker: exec %s failed: %s\n", argv[cmd_idx], strerror(errno));
		return 127;
	}

	char req[96];
	char rep[256];
	snprintf(req, sizeof(req), "ACQUIRE %c %s\n", des, safe_title);
	int r = ExchangeLine(fd, req, rep, sizeof(rep));
	if (r <= 0 || strncmp(rep, "OK ACQUIRED", 11) != 0) {
		fprintf(stderr,
		        "[Kyty launcher] zswap shrinker: policy=%s title=%s desired=%s effective=%c status=denied (%s; launching with host policy unchanged)\n",
		        policy, safe_title, DesiredLabel(des), sh, (r > 0) ? rep : "helper_io_error");
		close(fd);
		execvp(argv[cmd_idx], &argv[cmd_idx]);
		fprintf(stderr, "[Kyty launcher] zswap shrinker: exec %s failed: %s\n", argv[cmd_idx], strerror(errno));
		return 127;
	}

	fprintf(stderr, "[Kyty launcher] zswap shrinker: policy=%s title=%s%s %s\n",
	        policy, safe_title, prov ? " (provisional)" : "", rep);

	// Ensure lease socket stays in supervisor only (never inherited by emulator/Helix/Wine).
	fcntl(fd, F_SETFD, FD_CLOEXEC);

	signal(SIGPIPE, SIG_IGN);
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = ForwardSignal;
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);

	pid_t child = fork();
	if (child < 0) {
		fprintf(stderr, "[Kyty launcher] zswap shrinker: fork failed: %s\n", strerror(errno));
		ExchangeLine(fd, "RELEASE\n", rep, sizeof(rep));
		close(fd);
		return 127;
	}
	if (child == 0) {
		signal(SIGTERM, SIG_DFL);
		signal(SIGINT, SIG_DFL);
		signal(SIGHUP, SIG_DFL);
		signal(SIGPIPE, SIG_DFL);
		execvp(argv[cmd_idx], &argv[cmd_idx]);
		fprintf(stderr, "[Kyty launcher] zswap shrinker: exec %s failed: %s\n", argv[cmd_idx], strerror(errno));
		_exit(127);
	}
	g_child_pid = child;

	int status = 0;
	while (waitpid(child, &status, 0) < 0) {
		if (errno != EINTR) {
			break;
		}
	}
	g_child_pid = -1;

	char rel[256] = "";
	int  rn       = ExchangeLine(fd, "RELEASE\n", rel, sizeof(rel));
	close(fd);
	fprintf(stderr, "[Kyty launcher] zswap shrinker: release (%s)\n", (rn > 0) ? rel : "helper_disconnected_will_recover");

	if (WIFEXITED(status)) {
		return WEXITSTATUS(status);
	}
	if (WIFSIGNALED(status)) {
		return 128 + WTERMSIG(status);
	}
	return 1;
}
