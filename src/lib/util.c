/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "mesh11sd.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/* Start argv with stdout on a pipe and stderr discarded. Returns the
 * child pid and the read end of the pipe in *fd, or -1. */
static pid_t capture_open(char *const argv[], int *fd)
{
	int pipefd[2];
	pid_t pid;

	if (pipe(pipefd) < 0)
		return -1;
	pid = fork();
	if (pid < 0) {
		close(pipefd[0]);
		close(pipefd[1]);
		return -1;
	}
	if (pid == 0) {
		int devnull = open("/dev/null", O_WRONLY);
		close(pipefd[0]);
		if (dup2(pipefd[1], STDOUT_FILENO) < 0)
			_exit(127);
		close(pipefd[1]);
		if (devnull >= 0) {
			dup2(devnull, STDERR_FILENO);
			close(devnull);
		}
		execvp(argv[0], argv);
		_exit(127);
	}
	close(pipefd[1]);
	*fd = pipefd[0];
	return pid;
}

/* Wait for a capture_open() child. 0 if it exited with status 0, else -1. */
static int capture_wait(pid_t pid)
{
	int status;

	if (waitpid(pid, &status, 0) < 0)
		return -1;
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
		return -1;
	return 0;
}

int mesh_run_capture(char *const argv[], char *out, size_t outlen)
{
	int fd;
	pid_t pid;
	ssize_t n;
	size_t total = 0;

	pid = capture_open(argv, &fd);
	if (pid < 0)
		return -1;
	if (out && outlen) {
		out[0] = '\0';
		while (total + 1 < outlen &&
		       (n = read(fd, out + total, outlen - 1 - total)) > 0)
			total += (size_t)n;
		out[total] = '\0';
		/* drain anything left so the child can exit */
		{
			char sink[256];
			while (read(fd, sink, sizeof(sink)) > 0)
				;
		}
		while (total > 0 && (out[total - 1] == '\n' || out[total - 1] == '\r'))
			out[--total] = '\0';
	} else {
		char sink[256];
		while (read(fd, sink, sizeof(sink)) > 0)
			;
	}
	close(fd);
	return capture_wait(pid);
}

/*
 * Valid peer paths of a mesh interface, from "iw dev <iface> mpath dump".
 * The header, incomplete rows and phantom rows (next hop
 * 00:00:00:00:00:00) are left out. When out and outlen are given, the
 * complete valid lines are copied into out, one per line. Copying stops
 * at the first line that does not fit, so a shorter later line is never
 * added out of order, but every valid path is still counted.
 * Returns the number of valid peer paths, or -1 on failure.
 */
int mesh_get_peer_paths(const char *iface, char *out, size_t outlen)
{
	char *argv[] = { "iw", "dev", (char *)iface, "mpath", "dump", NULL };
	int fd, count = 0, header = 1, full = 0, failed = 0;
	pid_t pid;
	FILE *f;
	char *line = NULL;
	size_t cap = 0, used = 0;
	ssize_t len;

	if (out && outlen)
		out[0] = '\0';
	if (!iface || !iface[0])
		return -1;
	pid = capture_open(argv, &fd);
	if (pid < 0)
		return -1;
	f = fdopen(fd, "r");
	if (!f) {
		close(fd);
		capture_wait(pid);
		return -1;
	}

	while ((len = getline(&line, &cap, f)) >= 0) {
		char buf[512], *bp, *tok;
		char *toks[16];
		int nt = 0;
		size_t l = (size_t)len;

		if (header) {
			header = 0;
			continue;
		}
		while (l && (line[l - 1] == '\n' || line[l - 1] == '\r'))
			line[--l] = '\0';
		snprintf(buf, sizeof(buf), "%s", line);
		bp = buf;
		while (nt < 16 && (tok = strsep(&bp, " \t")) != NULL)
			if (*tok)
				toks[nt++] = tok;
		if (nt < 5 || strlen(toks[0]) != 17 || strlen(toks[1]) != 17)
			continue;
		if (!strcmp(toks[1], "00:00:00:00:00:00"))
			continue;
		count++;

		if (!out || !outlen || full)
			continue;
		if (used + l + 1 + 1 > outlen) {
			full = 1;
			continue;
		}
		memcpy(out + used, line, l);
		used += l;
		out[used++] = '\n';
		out[used] = '\0';
	}
	if (ferror(f))
		failed = 1;
	free(line);
	fclose(f);
	if (capture_wait(pid) != 0)
		failed = 1;
	return failed ? -1 : count;
}

static int mesh_sha256_hex_internal(const char *in, char *out, size_t outlen, int add_nl)
{
	char *argv[] = { "sha256sum", NULL };
	int pipefd[2];
	pid_t pid;
	int status;
	char buf[128];
	ssize_t n;
	size_t total = 0;
	size_t inlen;

	if (!in || !out || outlen < 65)
		return -1;
	inlen = strlen(in);
	if (pipe(pipefd) < 0)
		return -1;
	pid = fork();
	if (pid < 0) {
		close(pipefd[0]);
		close(pipefd[1]);
		return -1;
	}
	if (pid == 0) {
		int pstdin[2];
		if (pipe(pstdin) < 0)
			_exit(127);
		pid_t writer = fork();
		if (writer == 0) {
			close(pstdin[0]);
			close(pipefd[0]);
			close(pipefd[1]);
			if (inlen)
				write(pstdin[1], in, inlen);
			if (add_nl)
				write(pstdin[1], "\n", 1);
			close(pstdin[1]);
			_exit(0);
		}
		close(pstdin[1]);
		dup2(pstdin[0], STDIN_FILENO);
		close(pstdin[0]);
		close(pipefd[0]);
		dup2(pipefd[1], STDOUT_FILENO);
		close(pipefd[1]);
		int dn = open("/dev/null", O_WRONLY);
		if (dn >= 0) {
			dup2(dn, STDERR_FILENO);
			close(dn);
		}
		execvp("sha256sum", argv);
		_exit(127);
	}
	close(pipefd[1]);
	buf[0] = '\0';
	while (total + 1 < sizeof(buf) &&
	       (n = read(pipefd[0], buf + total, sizeof(buf) - 1 - total)) > 0)
		total += (size_t)n;
	buf[total] = '\0';
	close(pipefd[0]);
	waitpid(pid, &status, 0);
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
		return -1;
	for (n = 0; n < 64 && buf[n]; n++) {
		if (!((buf[n] >= '0' && buf[n] <= '9') ||
		      (buf[n] >= 'a' && buf[n] <= 'f')))
			break;
		out[n] = buf[n];
	}
	if (n != 64)
		return -1;
	out[64] = '\0';
	return 0;
}

/* v7 printf "...' | sha256sum — no trailing newline */
int mesh_sha256_hex(const char *in, char *out, size_t outlen)
{
	return mesh_sha256_hex_internal(in, out, outlen, 0);
}

/* v7 echo "..." | sha256sum — trailing newline included in digest */
int mesh_sha256_hex_echo(const char *in, char *out, size_t outlen)
{
	return mesh_sha256_hex_internal(in, out, outlen, 1);
}

/* sha256 of a file, as `sha256sum <path>`, 64 hex chars. */
int mesh_sha256_file(const char *path, char *out, size_t outlen)
{
	char sumout[128] = "";
	char *argv[] = { "sha256sum", (char *)path, NULL };

	if (!path || !path[0] || !out || outlen < 65)
		return -1;
	out[0] = '\0';
	if (mesh_run_capture(argv, sumout, sizeof(sumout)) != 0)
		return -1;
	if (sscanf(sumout, "%64s", out) != 1 || strlen(out) != 64)
		return -1;
	return 0;
}


int mesh_is_installed(const char *package)
{
	char out[512];
	char *apk_argv[] = { "apk", "list", "-I", (char *)package, NULL };
	char *opkg_argv[] = { "opkg", "list-installed", NULL };

	if (!package || !package[0])
		return 2;
	if (mesh_run_capture(apk_argv, out, sizeof(out)) == 0) {
		if (strstr(out, package))
			return 0;
		return 1;
	}
	if (mesh_run_capture(opkg_argv, out, sizeof(out)) == 0) {
		char needle[128];
		snprintf(needle, sizeof(needle), "%s ", package);
		if (strstr(out, needle) || strstr(out, package))
			return 0;
		return 1;
	}
	return 127;
}

int mesh_check_package_any(const char *const *names, int *installed_flags)
{
	int i, any = 1;

	for (i = 0; names[i]; i++) {
		int rc = mesh_is_installed(names[i]);
		if (installed_flags)
			installed_flags[i] = rc;
		if (rc == 0)
			any = 0;
	}
	return any;
}

static int path_is_busybox(const char *path)
{
	char link[256];
	ssize_t n;

	if (!path)
		return 0;
	n = readlink(path, link, sizeof(link) - 1);
	if (n < 0)
		return 0;
	link[n] = '\0';
	return strstr(link, "busybox") != NULL;
}

/* Search a file (binary or text) for a literal string. No extra deps. */
static int file_has_string(const char *path, const char *needle)
{
	FILE *f;
	char buf[4096];
	size_t nlen, n, keep = 0, i;

	if (!path || !needle || !needle[0])
		return 0;
	nlen = strlen(needle);
	if (nlen >= sizeof(buf))
		return 0;
	f = fopen(path, "r");
	if (!f)
		return 0;
	while ((n = fread(buf + keep, 1, sizeof(buf) - 1 - keep, f)) > 0) {
		size_t total = keep + n;

		for (i = 0; i + nlen <= total; i++) {
			if (memcmp(buf + i, needle, nlen) == 0) {
				fclose(f);
				return 1;
			}
		}
		if (total >= nlen) {
			memmove(buf, buf + total - (nlen - 1), nlen - 1);
			keep = nlen - 1;
		} else {
			keep = total;
		}
	}
	fclose(f);
	return 0;
}

/* /sbin/ip is iproute2 (ip-full), not a BusyBox applet. Package is fallback. */
static int has_ip_full(void)
{
	static const char *const paths[] = {
		"/sbin/ip", "/usr/sbin/ip", "/usr/bin/ip", NULL
	};
	int i;

	for (i = 0; paths[i]; i++) {
		if (access(paths[i], X_OK) != 0)
			continue;
		if (path_is_busybox(paths[i]))
			continue;
		if (file_has_string(paths[i], "iproute2"))
			return 1;
	}
	return mesh_is_installed("ip-full") == 0;
}

/*
 * A mesh-capable wpad/hostapd/wpa_supplicant has ieee80211s and SAE
 * compiled in. Package list is the v7 fallback.
 */
static int has_mesh_wpad(void)
{
	static const char *const paths[] = {
		"/usr/sbin/wpad", "/usr/sbin/hostapd",
		"/usr/sbin/wpa_supplicant", NULL
	};
	static const char *const pkgs[] = {
		"wpad-mbedtls", "wpad-wolfssl", "wpad-openssl",
		"wpad-mesh-mbedtls", "wpad-mesh-wolfssl", "wpad-mesh-openssl",
		NULL
	};
	int i;

	for (i = 0; paths[i]; i++) {
		if (access(paths[i], X_OK) != 0)
			continue;
		if (file_has_string(paths[i], "ieee80211s") &&
		    file_has_string(paths[i], "SAE"))
			return 1;
	}
	return mesh_check_package_any(pkgs, NULL) == 0;
}

int mesh_check_requirements(struct mesh_ctx *ctx)
{
	/* Bit 0: ath10k-ct present (must be absent)
	 * Bit 1: ip-full missing
	 * Bit 2: mesh-capable wpad missing
	 */
	static int last_mask = -1;
	static unsigned int calls;
	int mask = 0;

	if (mesh_is_installed("kmod-ath10k-ct") == 0)
		mask |= 1;
	if (!has_ip_full())
		mask |= 2;
	if (!has_mesh_wpad())
		mask |= 4;

	/* Log when the set of missing requirements changes, and repeat it
	 * every 3rd checkinterval while any are still missing, so the reason
	 * the node is waiting stays visible in the logs. */
	if (mask != last_mask)
		calls = 0;
	if (mask && calls++ % 3 == 0) {
		if (mask & 1)
			mesh_log_err(ctx, "Unable to autoconfigure. Please install ath10k NON ct drivers for mesh support");
		if (mask & 2)
			mesh_log_err(ctx, "Unable to autoconfigure. Please install package ip-full");
		if (mask & 4)
			mesh_log_err(ctx, "Unable to autoconfigure. Please install package wpad-mbedtls, wpad-wolfssl, wpad-openssl or an equivalent mesh only version");
	}
	last_mask = mask;
	return mask ? -1 : 0;
}

int mesh_file_write(const char *path, const char *content)
{
	FILE *f = fopen(path, "w");
	if (!f)
		return -1;
	fputs(content ? content : "", f);
	fclose(f);
	return 0;
}

int mesh_mkdir_p(const char *path)
{
	char tmp[256];
	size_t len, i;

	if (!path || !path[0])
		return -1;
	snprintf(tmp, sizeof(tmp), "%s", path);
	len = strlen(tmp);
	for (i = 1; i < len; i++) {
		if (tmp[i] == '/') {
			tmp[i] = '\0';
			mkdir(tmp, 0755);
			tmp[i] = '/';
		}
	}
	return mkdir(tmp, 0755) == 0 || errno == EEXIST ? 0 : -1;
}

int mesh_generate_ipv4_base(struct mesh_ctx *ctx, const char *seed, char *out,
			    size_t outlen, const char *ignore_ip)
{
	char hash[72];
	int i;
	/* v7 skiplist="168 167 8 1 0" */
	const int skips[] = { 168, 167, 8, 1, 0, -1 };

	if (!seed || !out || outlen < 16)
		return -1;
	out[0] = '\0';
	/* v7: printf "$seed" | sha256sum — no trailing newline */
	if (mesh_sha256_hex(seed, hash, sizeof(hash)) != 0)
		return -1;
	/*
	 * v7:
	 *   for i in $(seq 9 1 64); do
	 *     cpipsubnet=$((0x$(printf "$seed" | sha256sum | awk '{printf "%s", $1}' \
	 *         | tail -c$i | head -c2)))
	 * tail -c$i on a 64-char digest starts at offset (64 - i), then head -c2
	 * takes hash[offset] and hash[offset+1].
	 */
	for (i = 9; i <= 64; i++) {
		char pair[3];
		unsigned subnet;
		int s, skip = 0, is_used = 0;
		char show[65536];
		size_t hlen = strlen(hash);
		size_t offset;

		if ((size_t)i > hlen)
			continue;
		offset = hlen - (size_t)i; /* == 64 - i for a full sha256 hex digest */
		pair[0] = hash[offset];
		pair[1] = hash[offset + 1];
		pair[2] = '\0';
		subnet = (unsigned)strtoul(pair, NULL, 16);
		/* v7: if [ $cpipsubnet -ge 255 ]; then continue; fi */
		if (subnet >= 255)
			continue;
		for (s = 0; skips[s] >= 0; s++) {
			if ((int)subnet == skips[s]) {
				skip = 1;
				break;
			}
		}
		if (skip)
			continue;
		snprintf(out, outlen, "192.168.%u.1", subnet);
		/* Self is not "used elsewhere": ignore_ip is the address on the
		 * option we are about to set (lan or vtunlan). Without this,
		 * a second apply sees 192.168.111.1 as used and picks .102 —
		 * netifd then applies .102 (with brd) while restore_ipv4 adds
		 * .111 via ip addr add (no brd). */
		if (ignore_ip && ignore_ip[0] && strcmp(out, ignore_ip) == 0) {
			mesh_log_debug(ctx,
				       "Validated ipv4 address [ %s ] using seed value [ %s ] (i=%d pair=%s, already ours)",
				       out, seed, i, pair);
			return 0;
		}
		/* v7: is_used=$(uci show network | grep -c "$newipaddr") */
		{
			char *uargv[] = { "uci", "show", "network", NULL };
			if (mesh_run_capture(uargv, show, sizeof(show)) == 0) {
				const char *p = show;
				size_t nlen = strlen(out);
				while ((p = strstr(p, out)) != NULL) {
					is_used++;
					p += nlen;
				}
			}
		}
		if (is_used > 0)
			continue;
		mesh_log_debug(ctx,
			       "Validated ipv4 address [ %s ] using seed value [ %s ] (i=%d pair=%s)",
			       out, seed, i, pair);
		return 0;
	}
	return -1;
}

int mesh_apply_portal_ipv4(struct mesh_ctx *ctx)
{
	char seed[128];
	char newip[32];
	char setl[192];
	char cur[64] = "";
	char net[32];
	char batch[512];
	int applied = 0;

	/* v7 autostartup ~10925: when portal_use_default_ipv4=0, all nodes
	 * calculate the same address; portals keep proto=static and use it. */
	if (ctx->portal_use_default_ipv4 != 0) {
		mesh_log_debug(ctx, "portal ipv4: skipped (portal_use_default_ipv4=%d)",
			       ctx->portal_use_default_ipv4);
		return 0;
	}
	/* A CPE's mesh network is wan; its own routed subnet is lan (v7). */
	if (ctx->portal_detect == 3)
		snprintf(net, sizeof(net), "lan");
	else
		snprintf(net, sizeof(net), "%s",
			 ctx->auto_mesh_network[0] ? ctx->auto_mesh_network : "lan");
	if (ctx->portal_detect == 3) {
		if (!ctx->factory_mac[0])
			mesh_get_factory_mac(ctx, ctx->factory_mac, sizeof(ctx->factory_mac));
		snprintf(seed, sizeof(seed), "%s", ctx->factory_mac);
	} else {
		snprintf(seed, sizeof(seed), "%s", ctx->auto_mesh_id);
	}
	if (!seed[0]) {
		mesh_log_err(ctx, "portal ipv4: empty seed (auto_mesh_id/factory_mac)");
		return -1;
	}
	/* Current lan ipaddr (strip CIDR from stock list form) — ignore in is_used */
	{
		char key[96];
		char *slash;
		snprintf(key, sizeof(key), "network.%s.ipaddr", net);
		if (mesh_uci_get(key, cur, sizeof(cur)) == 0 && cur[0]) {
			slash = strchr(cur, '/');
			if (slash)
				*slash = '\0';
		} else {
			cur[0] = '\0';
		}
	}
	if (mesh_generate_ipv4_base(ctx, seed, newip, sizeof(newip),
				    cur[0] ? cur : NULL) != 0) {
		mesh_log_err(ctx, "portal ipv4: generate_ipv4_base failed");
		return -1;
	}
	/* Idempotent: already the stable portal address — do not rewrite UCI */
	if (cur[0] && strcmp(cur, newip) == 0) {
		mesh_log_debug(ctx, "portal ipv4: already [ %s ] on network.%s",
			       newip, net);
		return 0;
	}

	/* Atomic del+set: stock OpenWrt uses list ipaddr '192.168.1.1/24';
	 * v7 does set network.lan.ipaddr=... (no delete). del+set converts
	 * list→option cleanly so netifd sees a single non-CIDR address. */
	/* A CPE sets wan6 itself for its cpe_mode (mesh_cpe_stage_network). */
	snprintf(batch, sizeof(batch),
		 "del network.%s.ipaddr\n"
		 "set network.%s.ipaddr='%s'\n"
		 "set network.%s.netmask='255.255.255.0'\n"
		 "set network.%s.ip6assign='64'\n"
		 "%s",
		 net, net, newip, net, net,
		 ctx->portal_detect == 3 ? "" :
		 "set network.wan6.reqprefix='auto'\n"
		 "set network.wan6.reqaddress='try'\n");
	{
		char *argv[] = { "uci", "batch", NULL };
		int pipefd[2];
		pid_t pid;
		int status;
		if (pipe(pipefd) == 0) {
			pid = fork();
			if (pid == 0) {
				int dn;
				close(pipefd[1]);
				dup2(pipefd[0], 0);
				close(pipefd[0]);
				dn = open("/dev/null", O_WRONLY);
				if (dn >= 0) {
					dup2(dn, 1);
					dup2(dn, 2);
					close(dn);
				}
				execvp("uci", argv);
				_exit(127);
			}
			if (pid > 0) {
				close(pipefd[0]);
				dprintf(pipefd[1], "%s", batch);
				close(pipefd[1]);
				if (waitpid(pid, &status, 0) >= 0 &&
				    WIFEXITED(status) && WEXITSTATUS(status) == 0)
					applied = 1;
			} else {
				close(pipefd[0]);
				close(pipefd[1]);
			}
		}
	}
	if (!applied) {
		/* fallback: individual ops */
		snprintf(setl, sizeof(setl), "del network.%s.ipaddr", net);
		mesh_uci_batch_line(setl);
		snprintf(setl, sizeof(setl), "network.%s.ipaddr", net);
		if (mesh_uci_set(setl, newip) == 0)
			applied = 1;
		snprintf(setl, sizeof(setl), "network.%s.netmask", net);
		mesh_uci_set(setl, "255.255.255.0");
		snprintf(setl, sizeof(setl), "network.%s.ip6assign", net);
		mesh_uci_set(setl, "64");
		mesh_uci_set("network.wan6.reqprefix", "auto");
		mesh_uci_set("network.wan6.reqaddress", "try");
	}

	snprintf(setl, sizeof(setl), "network.%s.ipaddr", net);
	if (mesh_uci_get(setl, cur, sizeof(cur)) == 0)
		applied = (cur[0] && strncmp(cur, newip, strlen(newip)) == 0) ? 1 : 0;
	else
		applied = 0;

	mesh_log_notice(ctx,
			"portal ipv4: computed [ %s ] on network.%s applied=%s (uci now [ %s ])",
			newip, net, applied ? "yes" : "no",
			cur[0] ? cur : "-");
	return applied ? 0 : -1;
}

int mesh_sysfs_read_int(const char *path, int *out)
{
	FILE *f;
	int val;

	if (!path || !out)
		return -1;
	f = fopen(path, "r");
	if (!f)
		return -1;
	if (fscanf(f, "%d", &val) != 1) {
		fclose(f);
		return -1;
	}
	fclose(f);
	*out = val;
	return 0;
}

int mesh_sysfs_write_int_if_changed(const char *path, int want)
{
	int cur;
	FILE *f;

	if (!path)
		return -1;
	if (mesh_sysfs_read_int(path, &cur) == 0 && cur == want)
		return 0;
	f = fopen(path, "w");
	if (!f)
		return -1;
	fprintf(f, "%d\n", want);
	fclose(f);
	return 1;
}

/* Hash of the network config netifd last loaded, so a reload with nothing
 * new to apply can be skipped. uci show includes uncommitted changes. */
static char network_applied_hash[72];

static int network_config_hash(char *hash, size_t hashlen)
{
	static char out[32768];
	char *argv[] = { "uci", "-q", "show", "network", NULL };

	out[0] = '\0';
	if (mesh_run_capture(argv, out, sizeof(out)) != 0 || !out[0])
		return -1;
	return mesh_sha256_hex(out, hash, hashlen);
}

void mesh_network_mark_applied(void)
{
	if (network_config_hash(network_applied_hash, sizeof(network_applied_hash)) != 0)
		network_applied_hash[0] = '\0';
}

int mesh_network_reload_if_changed(struct mesh_ctx *ctx, const char *who)
{
	char hash[72];
	char *argv[] = { "/sbin/service", "network", "reload", NULL };

	if (network_applied_hash[0] &&
	    network_config_hash(hash, sizeof(hash)) == 0 &&
	    !strcmp(hash, network_applied_hash)) {
		mesh_log_debug(ctx, "%s: network config unchanged, reload skipped", who);
		return 0;
	}
	mesh_log_debug(ctx, "%s: network reload", who);
	mesh_watchdog_log(ctx);
	mesh_run_capture(argv, NULL, 0);
	mesh_network_mark_applied();
	mesh_wifi_check_after(ctx, who);
	return 1;
}

/*
 * v7 manage_wpad_loglevel: map wpad_debuglevel (0-5) onto the
 * wpa_supplicant command line in /etc/init.d/wpad:
 *   0-2 -q (quiet), 3 none (info), 4 -d (debug), 5 -dd (excessive).
 * The init script is rewritten, and wpad restarted, only when the flag
 * changes, so this is normally a single flash write after install.
 */
#define WPAD_INIT "/etc/init.d/wpad"

static int is_wpad_flag(const char *tok, size_t len)
{
	return (len == 2 && (!strncmp(tok, "-q", 2) || !strncmp(tok, "-d", 2))) ||
	       (len == 3 && !strncmp(tok, "-dd", 3));
}

int mesh_manage_wpad_loglevel(struct mesh_ctx *ctx)
{
	static char in[16384], out[20480];
	const char *target;
	char current[4] = "";
	char *line, *next;
	size_t used = 0, n;
	FILE *f;
	int found = 0;

	switch (ctx->wpad_debuglevel) {
	case 0: case 1: case 2: target = "-q"; break;
	case 4: target = "-d"; break;
	case 5: target = "-dd"; break;
	default: target = ""; break;
	}

	f = fopen(WPAD_INIT, "r");
	if (!f)
		return 0;
	n = fread(in, 1, sizeof(in) - 1, f);
	fclose(f);
	in[n] = '\0';

	/* Copy the script, rebuilding each "wpa_supplicant ..." command line
	 * without any -q/-d/-dd, then with the target flag after the name. */
	out[0] = '\0';
	for (line = in; line && *line; line = next) {
		char *cmd, *eol = strchr(line, '\n');

		next = eol ? eol + 1 : NULL;
		if (eol)
			*eol = '\0';
		cmd = strstr(line, "wpa_supplicant ");
		if (!cmd) {
			used += snprintf(out + used, sizeof(out) - used, "%s%s",
					 line, eol ? "\n" : "");
		} else {
			char *tok = cmd + strlen("wpa_supplicant ");

			found = 1;
			*cmd = '\0';
			used += snprintf(out + used, sizeof(out) - used, "%swpa_supplicant%s%s",
					 line, target[0] ? " " : "", target);
			while (*tok) {
				size_t tl = strcspn(tok, " ");

				if (is_wpad_flag(tok, tl)) {
					if (!current[0])
						snprintf(current, sizeof(current), "%.*s", (int)tl, tok);
				} else if (tl) {
					used += snprintf(out + used, sizeof(out) - used, " %.*s",
							 (int)tl, tok);
				}
				tok += tl;
				while (*tok == ' ')
					tok++;
			}
			if (eol)
				used += snprintf(out + used, sizeof(out) - used, "\n");
		}
		if (used >= sizeof(out) - 1)
			return -1;	/* would not fit, leave the script alone */
	}

	if (!found || !strcmp(current, target)) {
		mesh_log_debug(ctx, "wpa_supplicant verbosity unchanged");
		return 0;
	}

	/* Keep the original once, as v7 */
	if (access(WPAD_INIT ".original", F_OK) != 0) {
		char *cp[] = { "cp", "-p", WPAD_INIT, WPAD_INIT ".original", NULL };

		mesh_run_capture(cp, NULL, 0);
		mesh_log_info(ctx, "Created backup of original wpad init script");
	}
	f = fopen(WPAD_INIT ".mesh11sd", "w");
	if (!f)
		return -1;
	fputs(out, f);
	fclose(f);
	chmod(WPAD_INIT ".mesh11sd", 0755);
	if (rename(WPAD_INIT ".mesh11sd", WPAD_INIT) != 0) {
		unlink(WPAD_INIT ".mesh11sd");
		return -1;
	}
	mesh_log_notice(ctx, "Updated wpa_supplicant verbosity: wpad_debuglevel=%d -> %s",
			ctx->wpad_debuglevel, target[0] ? target : "default (INFO)");
	{
		char *argv[] = { WPAD_INIT, "restart", NULL };

		mesh_run_capture(argv, NULL, 0);
	}
	return 1;
}
