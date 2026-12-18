// kyty-zswap-helper: narrowly scoped privileged helper for per-game zswap shrinker leases.
//
// Scope: ONLY reads /sys/module/zswap/parameters/enabled and reads/writes
// /sys/module/zswap/parameters/shrinker_enabled (paths fixed at daemon startup; clients cannot
// specify paths). Manages a global flock + mutex, active lease table keyed by peer PID +
// /proc/<pid>/stat starttime, atomic persisted state for restart recovery, and external-change
// detection so unrelated administrator policy changes are never overwritten.
//
// Protocol (AF_UNIX SOCK_STREAM, newline-terminated ASCII, <=128 bytes):
//   STATUS
//     -> {"ok":true,"available":true|false,"reason":"...","zswap_enabled":"Y|N|?",
//         "shrinker":"Y|N|?","active_leases":N,"active_value":"Y"|"N"|null,
//         "saved_baseline":"Y"|"N"|null}
//   ACQUIRE <Y|N> [TITLE_ID]
//     -> OK ACQUIRED value=<Y|N> baseline=<Y|N> changed=<0|1> leases=<N>
//     -> ERR <CODE> <detail>
//   RELEASE
//     -> OK RELEASED restored=<0|1> value=<Y|N|?> reason=<reason> leases=<N>
//
// Lease lifetime: held while the client socket remains open (or while recovered PID+starttime
// remains alive after a daemon restart). Client crash / SIGKILL closes the socket immediately
// and triggers restoration when the last active lease ends.
//
// Build: cc -O2 -Wall -Wextra -Werror -pthread -o kyty-zswap-helper kyty-zswap-helper.c

#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_SOCKET "/run/kyty-zswap-helper/control.sock"
#define DEFAULT_STATE_DIR "/run/kyty-zswap-helper"
#define DEFAULT_SYSFS_SHRINKER "/sys/module/zswap/parameters/shrinker_enabled"
#define DEFAULT_SYSFS_ENABLED "/sys/module/zswap/parameters/enabled"
#define MAX_LEASES 64
#define MAX_LINE 128

struct Lease {
	uint64_t           id;
	pid_t              pid;
	unsigned long long starttime;
	char               desired; // 'Y' or 'N'
	char               title[40];
	int                attached; // 1 = owned by live client thread, 0 = recovered from state file
};

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static int             g_lock_fd = -1;
static int             g_listen_fd = -1;
static volatile sig_atomic_t g_stop = 0;

static const char* g_sock_path     = DEFAULT_SOCKET;
static const char* g_state_dir     = DEFAULT_STATE_DIR;
static const char* g_sysfs_shrink  = DEFAULT_SYSFS_SHRINKER;
static const char* g_sysfs_enabled = DEFAULT_SYSFS_ENABLED;
static int         g_gid           = -1;
static int         g_reap_ms       = 500;

static char g_state_path[512];
static char g_state_tmp[544];
static char g_lock_path[512];

static struct Lease g_leases[MAX_LEASES];
static size_t       g_lease_count   = 0;
static uint64_t     g_next_lease_id = 1;
static char         g_saved_baseline = 0; // 'Y', 'N', or 0 (none)
static char         g_last_written   = 0; // 'Y', 'N', or 0 (none)
static char         g_active_value   = 0; // 'Y', 'N', or 0 (none)

static void OnSignal(int sig) {
	(void)sig;
	g_stop = 1;
	if (g_listen_fd >= 0) {
		shutdown(g_listen_fd, SHUT_RDWR);
	}
}

static int LockStateFile(void) {
	if (g_lock_fd < 0) {
		return -EBADF;
	}
	while (flock(g_lock_fd, LOCK_EX) != 0) {
		if (errno != EINTR) {
			return -errno;
		}
	}
	return 0;
}

static void UnlockStateFile(void) {
	if (g_lock_fd >= 0) {
		flock(g_lock_fd, LOCK_UN);
	}
}

// Reads a single-character boolean sysfs file ('Y'/'N' or '1'/'0' normalized to 'Y'/'N').
// Returns 0 on success, or -errno.
static int ReadSysfsBool(const char* path, char* out) {
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		return -errno;
	}
	char    buf[32];
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	int     err = errno;
	close(fd);
	if (n < 0) {
		return -err;
	}
	buf[n] = '\0';
	for (ssize_t i = 0; i < n; i++) {
		if (buf[i] == ' ' || buf[i] == '\t' || buf[i] == '\n' || buf[i] == '\r') {
			continue;
		}
		if (buf[i] == 'Y' || buf[i] == 'y' || buf[i] == '1') {
			*out = 'Y';
			return 0;
		}
		if (buf[i] == 'N' || buf[i] == 'n' || buf[i] == '0') {
			*out = 'N';
			return 0;
		}
		return -EINVAL;
	}
	return -EINVAL;
}

// Writes 'Y' or 'N' to sysfs shrinker_enabled and verifies readback. Returns 0 or -errno.
static int WriteSysfsBool(const char* path, char val) {
	if (val != 'Y' && val != 'N') {
		return -EINVAL;
	}
	int fd = open(path, O_WRONLY | O_TRUNC | O_CLOEXEC);
	if (fd < 0) {
		return -errno;
	}
	char    msg[2] = {val, '\n'};
	ssize_t w      = write(fd, msg, 2);
	int     err    = errno;
	close(fd);
	if (w != 2) {
		return w < 0 ? -err : -EIO;
	}
	char check = 0;
	int  rc    = ReadSysfsBool(path, &check);
	if (rc != 0) {
		return rc;
	}
	if (check != val) {
		return -EIO;
	}
	return 0;
}

// Checks kernel/zswap availability. Returns 0 if writable & enabled, or -errno and sets reason string.
static int CheckZswapAvailable(char* zswap_en_out, char* shrinker_out, const char** reason_out) {
	char en = '?';
	char sh = '?';
	int  rc_en = ReadSysfsBool(g_sysfs_enabled, &en);
	int  rc_sh = ReadSysfsBool(g_sysfs_shrink, &sh);
	if (zswap_en_out) {
		*zswap_en_out = (rc_en == 0) ? en : '?';
	}
	if (shrinker_out) {
		*shrinker_out = (rc_sh == 0) ? sh : '?';
	}
	if (rc_sh == -ENOENT) {
		if (reason_out) *reason_out = "unsupported_kernel";
		return -ENOENT;
	}
	if (rc_sh == -EACCES || rc_sh == -EPERM) {
		if (reason_out) *reason_out = "permission_denied";
		return -EACCES;
	}
	if (rc_sh != 0) {
		if (reason_out) *reason_out = "sysfs_read_error";
		return rc_sh;
	}
	if (rc_en == 0 && en == 'N') {
		if (reason_out) *reason_out = "zswap_disabled";
		return -ENODEV;
	}
	if (access(g_sysfs_shrink, R_OK | W_OK) != 0) {
		int e = errno;
		if (reason_out) *reason_out = (e == EACCES || e == EPERM || e == EROFS) ? "permission_denied" : "sysfs_unwritable";
		return -e;
	}
	if (reason_out) *reason_out = "ok";
	return 0;
}

// Reads /proc/<pid>/stat to obtain process state and starttime (field 22).
// Returns 0 if process exists and is not a zombie ('Z'/'X'), else -ESRCH.
static int ReadPidStarttime(pid_t pid, unsigned long long* starttime_out) {
	if (pid <= 0) {
		return -ESRCH;
	}
	char path[64];
	snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		return -ESRCH;
	}
	char    buf[1024];
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0) {
		return -ESRCH;
	}
	buf[n] = '\0';
	char* rparen = strrchr(buf, ')');
	if (!rparen || rparen[1] != ' ') {
		return -ESRCH;
	}
	char* p = rparen + 2;
	char  state = *p;
	if (state == 'Z' || state == 'X' || state == 'x' || state == '\0') {
		return -ESRCH;
	}
	// Field 3 is `state`; skip to field 22 (`starttime`), which is 19 tokens after `state`.
	int field = 3;
	while (*p && field < 22) {
		while (*p && *p != ' ') p++;
		while (*p == ' ') p++;
		field++;
	}
	if (field != 22 || !isdigit((unsigned char)*p)) {
		return -ESRCH;
	}
	char*              end = NULL;
	unsigned long long st  = strtoull(p, &end, 10);
	if (end == p) {
		return -ESRCH;
	}
	if (starttime_out) {
		*starttime_out = st;
	}
	return 0;
}

static bool PidMatchesLease(pid_t pid, unsigned long long expected_st) {
	unsigned long long cur_st = 0;
	if (ReadPidStarttime(pid, &cur_st) != 0) {
		return false;
	}
	return cur_st == expected_st;
}

static int PersistStateLocked(void) {
	if (g_lease_count == 0 && g_saved_baseline == 0 && g_last_written == 0) {
		unlink(g_state_path);
		return 0;
	}
	int fd = open(g_state_tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0) {
		return -errno;
	}
	FILE* f = fdopen(fd, "w");
	if (!f) {
		int e = errno;
		close(fd);
		return -e;
	}
	fprintf(f, "{\n");
	fprintf(f, "  \"version\": 1,\n");
	if (g_saved_baseline) fprintf(f, "  \"saved_baseline\": \"%c\",\n", g_saved_baseline);
	else fprintf(f, "  \"saved_baseline\": null,\n");
	if (g_last_written) fprintf(f, "  \"last_written\": \"%c\",\n", g_last_written);
	else fprintf(f, "  \"last_written\": null,\n");
	if (g_active_value) fprintf(f, "  \"active_value\": \"%c\",\n", g_active_value);
	else fprintf(f, "  \"active_value\": null,\n");
	fprintf(f, "  \"leases\": [\n");
	for (size_t i = 0; i < g_lease_count; i++) {
		const struct Lease* l = &g_leases[i];
		fprintf(f, "    {\"id\": %llu, \"pid\": %d, \"starttime\": %llu, \"desired\": \"%c\", \"title\": \"%s\"}%s\n",
		        (unsigned long long)l->id, (int)l->pid, l->starttime, l->desired, l->title,
		        (i + 1 < g_lease_count) ? "," : "");
	}
	fprintf(f, "  ]\n");
	fprintf(f, "}\n");
	fflush(f);
	fsync(fileno(f));
	int ferr = ferror(f);
	fclose(f);
	if (ferr) {
		unlink(g_state_tmp);
		return -EIO;
	}
	if (rename(g_state_tmp, g_state_path) != 0) {
		int e = errno;
		unlink(g_state_tmp);
		return -e;
	}
	int dfd = open(g_state_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (dfd >= 0) {
		fsync(dfd);
		close(dfd);
	}
	return 0;
}

static bool IsValidTitleChar(char c) {
	return isalnum((unsigned char)c) || c == '_' || c == '-';
}

static void LoadStateLocked(void) {
	FILE* f = fopen(g_state_path, "re");
	if (!f) {
		return;
	}
	char line[256];
	g_lease_count    = 0;
	g_saved_baseline = 0;
	g_last_written   = 0;
	g_active_value   = 0;
	while (fgets(line, sizeof(line), f) != NULL) {
		char val = 0;
		if (sscanf(line, " \"saved_baseline\": \"%c\"", &val) == 1 && (val == 'Y' || val == 'N')) {
			g_saved_baseline = val;
		} else if (sscanf(line, " \"last_written\": \"%c\"", &val) == 1 && (val == 'Y' || val == 'N')) {
			g_last_written = val;
		} else if (sscanf(line, " \"active_value\": \"%c\"", &val) == 1 && (val == 'Y' || val == 'N')) {
			g_active_value = val;
		} else if (strstr(line, "\"pid\":") != NULL && g_lease_count < MAX_LEASES) {
			unsigned long long id = 0, st = 0;
			int                pid = 0;
			char               des = 0;
			char               title[40] = "";
			if (sscanf(line, " {\"id\": %llu, \"pid\": %d, \"starttime\": %llu, \"desired\": \"%c\", \"title\": \"%39[^\"]\"",
			           &id, &pid, &st, &des, title) >= 4 &&
			    (des == 'Y' || des == 'N') && pid > 0) {
				struct Lease* l = &g_leases[g_lease_count++];
				memset(l, 0, sizeof(*l));
				l->id        = id;
				l->pid       = (pid_t)pid;
				l->starttime = st;
				l->desired   = des;
				l->attached  = 0;
				snprintf(l->title, sizeof(l->title), "%s", title);
				if (id >= g_next_lease_id) {
					g_next_lease_id = id + 1;
				}
			}
		}
	}
	fclose(f);
	fprintf(stderr, "kyty-zswap-helper: recovered state (baseline=%c last_written=%c leases=%zu)\n",
	        g_saved_baseline ? g_saved_baseline : '-', g_last_written ? g_last_written : '-', g_lease_count);
}

// Restores saved_baseline if no active leases remain and no external policy change occurred.
// Returns restored (0/1), sets final_val and reason.
static int MaybeRestoreLocked(char* final_val_out, const char** reason_out) {
	if (g_lease_count > 0) {
		if (final_val_out) *final_val_out = g_active_value ? g_active_value : '?';
		if (reason_out) *reason_out = "other_leases_active";
		return 0;
	}
	if (g_saved_baseline == 0 && g_last_written == 0) {
		char cur = '?';
		ReadSysfsBool(g_sysfs_shrink, &cur);
		if (final_val_out) *final_val_out = cur;
		if (reason_out) *reason_out = "no_baseline";
		PersistStateLocked();
		return 0;
	}
	char cur = '?';
	int  rc  = ReadSysfsBool(g_sysfs_shrink, &cur);
	int  restored = 0;
	const char* reason = "already_baseline";

	if (rc != 0) {
		fprintf(stderr, "kyty-zswap-helper: cannot read %s during restore: %s\n", g_sysfs_shrink, strerror(-rc));
		reason = "sysfs_read_error";
	} else if (g_last_written != 0 && cur != g_last_written) {
		fprintf(stderr, "kyty-zswap-helper: external policy change detected (expected %c, found %c); preserving external policy\n",
		        g_last_written, cur);
		reason = "external_change_preserved";
	} else if (g_saved_baseline != 0 && cur != g_saved_baseline) {
		int wrc = WriteSysfsBool(g_sysfs_shrink, g_saved_baseline);
		if (wrc == 0) {
			fprintf(stderr, "kyty-zswap-helper: restored %s %c -> %c\n", g_sysfs_shrink, cur, g_saved_baseline);
			cur      = g_saved_baseline;
			restored = 1;
			reason   = "restored";
		} else {
			fprintf(stderr, "kyty-zswap-helper: failed to restore %s to %c: %s\n", g_sysfs_shrink, g_saved_baseline, strerror(-wrc));
			reason = "restore_write_failed";
		}
	} else {
		fprintf(stderr, "kyty-zswap-helper: lease ended; %s already at baseline %c\n", g_sysfs_shrink, cur);
		reason = "already_baseline";
	}

	g_saved_baseline = 0;
	g_last_written   = 0;
	g_active_value   = 0;
	PersistStateLocked();
	if (final_val_out) *final_val_out = cur;
	if (reason_out) *reason_out = reason;
	return restored;
}

// Prunes any unattached (recovered) leases whose (pid, starttime) is no longer alive.
// Triggers restoration if that brings active leases to 0.
static void ReapRecoveredLocked(void) {
	bool changed = false;
	for (size_t i = 0; i < g_lease_count;) {
		if (!g_leases[i].attached && !PidMatchesLease(g_leases[i].pid, g_leases[i].starttime)) {
			fprintf(stderr, "kyty-zswap-helper: reaped dead recovered lease id=%llu pid=%d title=%s\n",
			        (unsigned long long)g_leases[i].id, (int)g_leases[i].pid, g_leases[i].title);
			memmove(&g_leases[i], &g_leases[i + 1], (g_lease_count - i - 1) * sizeof(g_leases[0]));
			g_lease_count--;
			changed = true;
		} else {
			i++;
		}
	}
	if (changed || (g_lease_count == 0 && (g_saved_baseline != 0 || g_last_written != 0))) {
		if (g_lease_count == 0) {
			MaybeRestoreLocked(NULL, NULL);
		} else {
			PersistStateLocked();
		}
	}
}

static bool HasUnattachedLeasesLocked(void) {
	for (size_t i = 0; i < g_lease_count; i++) {
		if (!g_leases[i].attached) {
			return true;
		}
	}
	return false;
}

static void* ReaperThread(void* arg) {
	(void)arg;
	while (!g_stop) {
		struct timespec ts = {g_reap_ms / 1000, (long)(g_reap_ms % 1000) * 1000000L};
		nanosleep(&ts, NULL);
		if (g_stop) break;
		pthread_mutex_lock(&g_mu);
		if (HasUnattachedLeasesLocked() || (g_lease_count == 0 && (g_saved_baseline != 0 || g_last_written != 0))) {
			if (LockStateFile() == 0) {
				ReapRecoveredLocked();
				UnlockStateFile();
			}
		}
		pthread_mutex_unlock(&g_mu);
	}
	return NULL;
}

static ssize_t SendAll(int fd, const char* buf, size_t len) {
	size_t off = 0;
	while (off < len) {
		ssize_t n = send(fd, buf + off, len - off, MSG_NOSIGNAL);
		if (n < 0) {
			if (errno == EINTR) continue;
			return -1;
		}
		off += (size_t)n;
	}
	return (ssize_t)off;
}

// Reads one newline-terminated line into `out` (up to cap-1 bytes).
// Returns >0 length, 0 on EOF, -1 on error, -2 on line too long.
static int ReadLine(int fd, char* out, size_t cap) {
	size_t n = 0;
	while (n + 1 < cap) {
		char    c = 0;
		ssize_t r = recv(fd, &c, 1, 0);
		if (r == 0) {
			return n == 0 ? 0 : (int)n;
		}
		if (r < 0) {
			if (errno == EINTR) continue;
			return -1;
		}
		if (c == '\n') {
			out[n] = '\0';
			if (n > 0 && out[n - 1] == '\r') out[--n] = '\0';
			return (int)n;
		}
		out[n++] = c;
	}
	return -2;
}

static void RemoveLeaseByIdLocked(uint64_t lease_id) {
	for (size_t i = 0; i < g_lease_count; i++) {
		if (g_leases[i].id == lease_id) {
			memmove(&g_leases[i], &g_leases[i + 1], (g_lease_count - i - 1) * sizeof(g_leases[0]));
			g_lease_count--;
			return;
		}
	}
}

static void* ClientThread(void* arg) {
	const int c        = (int)(intptr_t)arg;
	uint64_t  lease_id = 0;

	struct ucred cr;
	socklen_t    crlen = sizeof(cr);
	memset(&cr, 0, sizeof(cr));
	if (getsockopt(c, SOL_SOCKET, SO_PEERCRED, &cr, &crlen) != 0) {
		close(c);
		return NULL;
	}

	char line[MAX_LINE];
	char rep[512];
	for (;;) {
		int n = ReadLine(c, line, sizeof(line));
		if (n == 0 || n == -1) {
			break;
		}
		if (n == -2) {
			snprintf(rep, sizeof(rep), "ERR EINVAL line_too_long\n");
			SendAll(c, rep, strlen(rep));
			break;
		}
		if (strcmp(line, "STATUS") == 0) {
			pthread_mutex_lock(&g_mu);
			LockStateFile();
			ReapRecoveredLocked();
			char        en = '?', sh = '?';
			const char* reason = "ok";
			int         avail  = CheckZswapAvailable(&en, &sh, &reason) == 0;
			char        av[8]  = "null";
			char        bl[8]  = "null";
			if (g_active_value) snprintf(av, sizeof(av), "\"%c\"", g_active_value);
			if (g_saved_baseline) snprintf(bl, sizeof(bl), "\"%c\"", g_saved_baseline);
			snprintf(rep, sizeof(rep),
			         "{\"ok\":true,\"available\":%s,\"reason\":\"%s\",\"zswap_enabled\":\"%c\",\"shrinker\":\"%c\","
			         "\"active_leases\":%zu,\"active_value\":%s,\"saved_baseline\":%s}\n",
			         avail ? "true" : "false", reason, en, sh, g_lease_count, av, bl);
			UnlockStateFile();
			pthread_mutex_unlock(&g_mu);
			if (SendAll(c, rep, strlen(rep)) < 0) break;
		} else if (strncmp(line, "ACQUIRE ", 8) == 0) {
			const char* p    = line + 8;
			char        want = p[0];
			char        title[40] = "unknown";
			bool        valid = (want == 'Y' || want == 'N') && (p[1] == '\0' || p[1] == ' ');
			if (valid && p[1] == ' ') {
				const char* t = p + 2;
				size_t      tl = strlen(t);
				if (tl == 0 || tl > 32) {
					valid = false;
				} else {
					for (size_t i = 0; i < tl; i++) {
						if (!IsValidTitleChar(t[i])) {
							valid = false;
							break;
						}
					}
					if (valid) {
						snprintf(title, sizeof(title), "%s", t);
					}
				}
			}
			if (!valid) {
				snprintf(rep, sizeof(rep), "ERR EINVAL invalid_arguments\n");
				if (SendAll(c, rep, strlen(rep)) < 0) break;
				continue;
			}
			pthread_mutex_lock(&g_mu);
			LockStateFile();
			ReapRecoveredLocked();
			if (lease_id != 0) {
				snprintf(rep, sizeof(rep), "ERR EALREADY already_held\n");
			} else if (g_lease_count >= MAX_LEASES) {
				snprintf(rep, sizeof(rep), "ERR ENOSPC too_many_leases\n");
			} else {
				char        en = '?', sh = '?';
				const char* reason = "ok";
				int         avail  = CheckZswapAvailable(&en, &sh, &reason);
				if (avail != 0) {
					const char* code = (avail == -ENOENT) ? "ENOENT" : (avail == -ENODEV) ? "ENODEV" : (avail == -EACCES || avail == -EPERM) ? "EACCES" : "EIO";
					snprintf(rep, sizeof(rep), "ERR %s %s\n", code, reason);
				} else if (g_lease_count > 0 && g_active_value != want) {
					snprintf(rep, sizeof(rep), "ERR EBUSY conflict_active_lease active=%c holders=%zu\n", g_active_value, g_lease_count);
				} else {
					unsigned long long st = 0;
					if (ReadPidStarttime(cr.pid, &st) != 0) {
						snprintf(rep, sizeof(rep), "ERR ESRCH peer_gone\n");
					} else {
						int  changed = 0;
						int  wrc     = 0;
						char prev_bl = g_saved_baseline;
						char prev_lw = g_last_written;
						char prev_av = g_active_value;
						if (g_lease_count == 0) {
							g_saved_baseline = sh;
							g_active_value   = want;
							g_last_written   = want;
							if (sh != want) {
								wrc     = WriteSysfsBool(g_sysfs_shrink, want);
								changed = (wrc == 0) ? 1 : 0;
							}
						}
						if (wrc != 0) {
							g_saved_baseline = prev_bl;
							g_last_written   = prev_lw;
							g_active_value   = prev_av;
							fprintf(stderr, "kyty-zswap-helper: write %c to %s failed: %s\n", want, g_sysfs_shrink, strerror(-wrc));
							snprintf(rep, sizeof(rep), "ERR EIO write_failed\n");
						} else {
							struct Lease* l = &g_leases[g_lease_count++];
							memset(l, 0, sizeof(*l));
							l->id        = g_next_lease_id++;
							l->pid       = cr.pid;
							l->starttime = st;
							l->desired   = want;
							l->attached  = 1;
							snprintf(l->title, sizeof(l->title), "%s", title);
							lease_id = l->id;
							PersistStateLocked();
							fprintf(stderr,
							        "kyty-zswap-helper: acquired lease id=%llu pid=%d uid=%u title=%s desired=%c baseline=%c changed=%d leases=%zu\n",
							        (unsigned long long)lease_id, (int)cr.pid, (unsigned)cr.uid, title, want, g_saved_baseline, changed, g_lease_count);
							snprintf(rep, sizeof(rep), "OK ACQUIRED value=%c baseline=%c changed=%d leases=%zu\n",
							         want, g_saved_baseline, changed, g_lease_count);
						}
					}
				}
			}
			UnlockStateFile();
			pthread_mutex_unlock(&g_mu);
			if (SendAll(c, rep, strlen(rep)) < 0) break;
		} else if (strcmp(line, "RELEASE") == 0) {
			pthread_mutex_lock(&g_mu);
			LockStateFile();
			ReapRecoveredLocked();
			if (lease_id != 0) {
				RemoveLeaseByIdLocked(lease_id);
				lease_id = 0;
			}
			char        final_val = '?';
			const char* reason    = "ok";
			int         restored  = MaybeRestoreLocked(&final_val, &reason);
			snprintf(rep, sizeof(rep), "OK RELEASED restored=%d value=%c reason=%s leases=%zu\n",
			         restored, final_val, reason, g_lease_count);
			UnlockStateFile();
			pthread_mutex_unlock(&g_mu);
			if (SendAll(c, rep, strlen(rep)) < 0) break;
		} else {
			snprintf(rep, sizeof(rep), "ERR EINVAL unknown_command\n");
			if (SendAll(c, rep, strlen(rep)) < 0) break;
		}
	}

	close(c);
	if (lease_id != 0) {
		pthread_mutex_lock(&g_mu);
		LockStateFile();
		ReapRecoveredLocked();
		RemoveLeaseByIdLocked(lease_id);
		lease_id = 0;
		char        final_val = '?';
		const char* reason    = "disconnect";
		int         restored  = MaybeRestoreLocked(&final_val, &reason);
		fprintf(stderr, "kyty-zswap-helper: client pid=%d disconnected (restored=%d value=%c reason=%s leases=%zu)\n",
		        (int)cr.pid, restored, final_val, reason, g_lease_count);
		UnlockStateFile();
		pthread_mutex_unlock(&g_mu);
	}
	return NULL;
}

static void Usage(void) {
	fprintf(stderr,
	        "usage: kyty-zswap-helper [--socket PATH] [--state-dir DIR] [--gid GID]\n"
	        "                         [--sysfs-shrinker PATH] [--sysfs-enabled PATH] [--reap-ms N]\n");
}

int main(int argc, char** argv) {
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) {
			g_sock_path = argv[++i];
		} else if (strcmp(argv[i], "--state-dir") == 0 && i + 1 < argc) {
			g_state_dir = argv[++i];
		} else if (strcmp(argv[i], "--gid") == 0 && i + 1 < argc) {
			g_gid = atoi(argv[++i]);
		} else if (strcmp(argv[i], "--sysfs-shrinker") == 0 && i + 1 < argc) {
			g_sysfs_shrink = argv[++i];
		} else if (strcmp(argv[i], "--sysfs-enabled") == 0 && i + 1 < argc) {
			g_sysfs_enabled = argv[++i];
		} else if (strcmp(argv[i], "--reap-ms") == 0 && i + 1 < argc) {
			g_reap_ms = atoi(argv[++i]);
			if (g_reap_ms < 50) g_reap_ms = 50;
			if (g_reap_ms > 5000) g_reap_ms = 5000;
		} else {
			Usage();
			return 2;
		}
	}

	signal(SIGPIPE, SIG_IGN);
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = OnSignal;
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);

	if (mkdir(g_state_dir, 0755) != 0 && errno != EEXIST) {
		fprintf(stderr, "kyty-zswap-helper: mkdir %s: %s\n", g_state_dir, strerror(errno));
		return 1;
	}
	snprintf(g_state_path, sizeof(g_state_path), "%s/state.json", g_state_dir);
	snprintf(g_state_tmp, sizeof(g_state_tmp), "%s/state.json.tmp", g_state_dir);
	snprintf(g_lock_path, sizeof(g_lock_path), "%s/state.lock", g_state_dir);

	g_lock_fd = open(g_lock_path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (g_lock_fd < 0) {
		fprintf(stderr, "kyty-zswap-helper: open %s: %s\n", g_lock_path, strerror(errno));
		return 1;
	}

	// Recover persisted leases from a prior daemon run / restart.
	pthread_mutex_lock(&g_mu);
	LockStateFile();
	LoadStateLocked();
	ReapRecoveredLocked();
	UnlockStateFile();
	pthread_mutex_unlock(&g_mu);

	g_listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (g_listen_fd < 0) {
		fprintf(stderr, "kyty-zswap-helper: socket: %s\n", strerror(errno));
		return 1;
	}
	struct sockaddr_un addr;
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	if (strlen(g_sock_path) >= sizeof(addr.sun_path)) {
		fprintf(stderr, "kyty-zswap-helper: socket path too long: %s\n", g_sock_path);
		return 1;
	}
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", g_sock_path);
	unlink(g_sock_path);
	if (bind(g_listen_fd, (struct sockaddr*)&addr, sizeof(addr)) != 0 || listen(g_listen_fd, 16) != 0) {
		fprintf(stderr, "kyty-zswap-helper: bind/listen %s: %s\n", g_sock_path, strerror(errno));
		return 1;
	}
	if (g_gid >= 0) {
		if (chown(g_sock_path, 0, (gid_t)g_gid) != 0) {
			fprintf(stderr, "kyty-zswap-helper: chown %s gid %d: %s\n", g_sock_path, g_gid, strerror(errno));
		}
		if (chmod(g_sock_path, 0660) != 0) {
			fprintf(stderr, "kyty-zswap-helper: chmod 0660 %s: %s\n", g_sock_path, strerror(errno));
		}
	} else {
		chmod(g_sock_path, 0660);
	}

	pthread_t reaper;
	if (pthread_create(&reaper, NULL, ReaperThread, NULL) != 0) {
		fprintf(stderr, "kyty-zswap-helper: failed to start reaper thread\n");
		return 1;
	}

	char        en = '?', sh = '?';
	const char* reason = "ok";
	CheckZswapAvailable(&en, &sh, &reason);
	fprintf(stderr, "kyty-zswap-helper: listening on %s (sysfs=%s zswap=%c shrinker=%c status=%s)\n",
	        g_sock_path, g_sysfs_shrink, en, sh, reason);

	while (!g_stop) {
		int c = accept4(g_listen_fd, NULL, NULL, SOCK_CLOEXEC);
		if (c < 0) {
			if (errno == EINTR) continue;
			if (g_stop) break;
			continue;
		}
		pthread_t t;
		if (pthread_create(&t, NULL, ClientThread, (void*)(intptr_t)c) != 0) {
			close(c);
			continue;
		}
		pthread_detach(t);
	}

	pthread_join(reaper, NULL);
	close(g_listen_fd);
	unlink(g_sock_path);
	close(g_lock_fd);
	fprintf(stderr, "kyty-zswap-helper: stopped cleanly (active leases persisted=%zu)\n", g_lease_count);
	return 0;
}
