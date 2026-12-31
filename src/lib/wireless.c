/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "mesh11sd.h"

#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

int mesh_get_mesh_iflist(struct mesh_ctx *ctx)
{
	char out[4096];
	char *argv[] = { "iw", "dev", NULL };
	char *p, *line;
	char iface[64];

	ctx->iflist_count = 0;
	if (mesh_run_capture(argv, out, sizeof(out)) != 0)
		return -1;
	p = out;
	while ((line = strsep(&p, "\n")) != NULL) {
		char *ip;
		if (!(ip = strstr(line, "Interface ")))
			continue;
		ip += 10;
		while (*ip == ' ')
			ip++;
		sscanf(ip, "%63s", iface);
		{
			char info[1024];
			char *iargv[] = { "iw", "dev", iface, "info", NULL };
			if (mesh_run_capture(iargv, info, sizeof(info)) != 0)
				continue;
			if (strstr(info, "type mesh") || strstr(info, "type Mesh") ||
			    strstr(info, "\ttype mesh")) {
				if (ctx->iflist_count < MESH11SD_MAX_IFACES) {
					snprintf(ctx->iflist[ctx->iflist_count],
						 sizeof(ctx->iflist[0]), "%s", iface);
					ctx->iflist_count++;
				}
			}
		}
	}
	return 0;
}

int mesh_iface_is_up(const char *ifname)
{
	char out[512];
	char *argv[] = { "ip", "link", "show", (char *)ifname, NULL };

	if (!ifname || !ifname[0])
		return 0;
	if (mesh_run_capture(argv, out, sizeof(out)) != 0)
		return 0;
	if (strstr(out, "state UP") || strstr(out, "state UNKNOWN"))
		return 1;
	return 0;
}

/* Stream `iw phy <phy> info` line-by-line. Full dump on Wi-Fi 7 can exceed 32KB
 * (mt7996e ~730+ lines); fixed buffers truncate before late sections. */
int mesh_phy_info_has(const char *phy, const char *needle)
{
	char *argv[] = { "iw", "phy", (char *)phy, "info", NULL };
	int pipefd[2];
	pid_t pid;
	FILE *fp;
	char line[1024];
	int found = 0;
	int status;

	if (!phy || !phy[0] || !needle || !needle[0])
		return 0;
	if (pipe(pipefd) < 0)
		return 0;
	pid = fork();
	if (pid < 0) {
		close(pipefd[0]);
		close(pipefd[1]);
		return 0;
	}
	if (pid == 0) {
		int dn;
		close(pipefd[0]);
		dup2(pipefd[1], 1);
		close(pipefd[1]);
		dn = open("/dev/null", O_WRONLY);
		if (dn >= 0) {
			dup2(dn, 2);
			close(dn);
		}
		execvp(argv[0], argv);
		_exit(127);
	}
	close(pipefd[1]);
	fp = fdopen(pipefd[0], "r");
	if (!fp) {
		close(pipefd[0]);
		waitpid(pid, &status, 0);
		return 0;
	}
	while (fgets(line, sizeof(line), fp)) {
		if (strstr(line, needle)) {
			found = 1;
			break;
		}
	}
	fclose(fp);
	waitpid(pid, &status, 0);
	return found;
}

/* v7 mobility_settings multi-band check:
 *   multi_band=$(iw phy "$phy" info | sed -n '/Supported wiphy radios/,/Globally valid interface combinations/{
 *     /Supported wiphy radios/d
 *     /Globally valid interface combinations/q
 *     p
 *   }')
 * Non-empty body between the two markers => MLO multi-band wiphy.
 */
int mesh_phy_is_multi_band(const char *phy)
{
	char *argv[] = { "iw", "phy", (char *)phy, "info", NULL };
	int pipefd[2];
	pid_t pid;
	FILE *fp;
	char line[1024];
	int in_section = 0;
	int has_body = 0;
	int status;

	if (!phy || !phy[0])
		return 0;
	if (pipe(pipefd) < 0)
		return 0;
	pid = fork();
	if (pid < 0) {
		close(pipefd[0]);
		close(pipefd[1]);
		return 0;
	}
	if (pid == 0) {
		int dn;
		close(pipefd[0]);
		dup2(pipefd[1], 1);
		close(pipefd[1]);
		dn = open("/dev/null", O_WRONLY);
		if (dn >= 0) {
			dup2(dn, 2);
			close(dn);
		}
		execvp(argv[0], argv);
		_exit(127);
	}
	close(pipefd[1]);
	fp = fdopen(pipefd[0], "r");
	if (!fp) {
		close(pipefd[0]);
		waitpid(pid, &status, 0);
		return 0;
	}
	while (fgets(line, sizeof(line), fp)) {
		if (!in_section) {
			if (strstr(line, "Supported wiphy radios"))
				in_section = 1;
			continue;
		}
		if (strstr(line, "Globally valid interface combinations"))
			break;
		/* v7 sed `p`: any line in the range counts (blank or not) */
		has_body = 1;
	}
	fclose(fp);
	waitpid(pid, &status, 0);
	return has_body;
}

int mesh_ensure_iface_arp_multicast(struct mesh_ctx *ctx, const char *ifname)
{
	char out[1024];
	char *argv[] = { "ip", "link", "show", (char *)ifname, NULL };
	int arp_on, mcast_on;

	if (!ifname || !ifname[0])
		return -1;
	if (mesh_run_capture(argv, out, sizeof(out)) != 0)
		return -1;
	/* ip link lists NOARP when ARP is off; MULTICAST when multicast is on */
	arp_on = (strstr(out, "NOARP") == NULL);
	mcast_on = (strstr(out, "MULTICAST") != NULL);
	if (!arp_on) {
		char *a[] = { "ip", "link", "set", (char *)ifname, "arp", "on", NULL };

		mesh_run_capture(a, NULL, 0);
		mesh_log_info(ctx, "Old value:%s arp=off, Setting new value:arp=on",
			      ifname);
	}
	if (!mcast_on) {
		char *a[] = { "ip", "link", "set", (char *)ifname, "multicast", "on", NULL };

		mesh_run_capture(a, NULL, 0);
		mesh_log_info(ctx,
			      "Old value:%s multicast=off, Setting new value:multicast=on",
			      ifname);
	}
	return 0;
}

int mesh_wait_for_interface(struct mesh_ctx *ctx, const char *ifname,
			    char *status_out, size_t status_len)
{
	int i;
	char out[512];
	char *argv[] = { "ip", "link", "show", (char *)ifname, NULL };

	snprintf(status_out, status_len, "down");
	for (i = 0; i < ctx->interface_timeout; i++) {
		if (mesh_run_capture(argv, out, sizeof(out)) == 0) {
			if (strstr(out, "state UP") || strstr(out, "state UNKNOWN")) {
				snprintf(status_out, status_len, "up");
				return 0;
			}
		}
		sleep(1);
	}
	mesh_log_debug(ctx, "%s is not up - giving up for now.", ifname);
	return -1;
}


/* After `wifi`, wait until every enabled AP/mesh wifi-iface is live in
 * hostapd or wpa_supplicant. On a shared wiphy (mt7996e phy0 = 2g+5g)
 * a burst of phy/bridge/mesh_param writes during 5g bring-up leaves
 * the AP ENABLED but unable to associate. v7 only avoids this because
 * its shell is slow enough that 5g is already up. */
#define WIFI_ENABLED_WAIT_TRIES	60	/* 30s at 500ms */
#define WIFI_ENABLED_POLL_US	500000
#define WIFI_ENABLED_SETTLE_S	2
#define WIFI_DARK_POLLS		6	/* 3s of hostapd ENABLED but vif dark */
#define WIFI_DARK_COOLDOWN_S	300	/* one radio recovery per 5 minutes */
#define WIFI_DARK_MAX		8
#define WIFI_AFTER_RELOAD_S	3	/* let netifd start its own reload */

static int wifi_section_from_mode_line(const char *line, char *sect, size_t sectlen)
{
	const char *dot, *dot2, *eq;

	if (!line || !sect || sectlen == 0)
		return -1;
	sect[0] = '\0';
	dot = strchr(line, '.');
	if (!dot)
		return -1;
	dot2 = strchr(dot + 1, '.');
	eq = strchr(line, '=');
	if (!dot2 || !eq || dot2 > eq)
		return -1;
	{
		size_t n = (size_t)(dot2 - (dot + 1));
		if (n >= sectlen)
			n = sectlen - 1;
		memcpy(sect, dot + 1, n);
		sect[n] = '\0';
	}
	return sect[0] ? 0 : -1;
}

static int uci_is_disabled(const char *tuple)
{
	char val[32];

	if (mesh_uci_get(tuple, val, sizeof(val)) != 0 || !val[0])
		return 0;
	return atoi(val) != 0;
}

static int mesh_iface_is_ready(const char *ifname)
{
	char info[2048];
	char *argv[] = { "iw", "dev", (char *)ifname, "info", NULL };

	if (!ifname || !ifname[0])
		return 0;
	if (mesh_run_capture(argv, info, sizeof(info)) != 0)
		return 0;
	if (!strstr(info, "type mesh point") && !strstr(info, "type Mesh"))
		return 0;
	/* A channel means the mesh vif has finished starting */
	if (strstr(info, "channel "))
		return 1;
	return mesh_iface_is_up(ifname);
}

static int tally_uci_show_mode_line(const char *line, int *nap, int *nmesh,
				    char mesh_ifs[][32], int max_mesh, int *nifs)
{
	char sect[96], key[160], device[64], ifname[64];
	int is_ap = (strstr(line, ".mode='ap'") != NULL ||
		     strstr(line, ".mode=ap") != NULL);
	int is_mesh = (strstr(line, ".mode='mesh'") != NULL ||
		       strstr(line, ".mode=mesh") != NULL);

	if (!is_ap && !is_mesh)
		return 0;
	if (wifi_section_from_mode_line(line, sect, sizeof(sect)) != 0)
		return 0;
	snprintf(key, sizeof(key), "wireless.%s.disabled", sect);
	if (uci_is_disabled(key))
		return 0;
	snprintf(key, sizeof(key), "wireless.%s.device", sect);
	if (mesh_uci_get(key, device, sizeof(device)) == 0 && device[0]) {
		snprintf(key, sizeof(key), "wireless.%s.disabled", device);
		if (uci_is_disabled(key))
			return 0;
	}
	if (is_ap)
		(*nap)++;
	if (is_mesh) {
		(*nmesh)++;
		snprintf(key, sizeof(key), "wireless.%s.ifname", sect);
		ifname[0] = '\0';
		if (mesh_uci_get(key, ifname, sizeof(ifname)) == 0 &&
		    ifname[0] && *nifs < max_mesh) {
			snprintf(mesh_ifs[*nifs], 32, "%s", ifname);
			(*nifs)++;
		}
	}
	return 1;
}

static int count_from_uci_show_stream(int *nap, int *nmesh,
				      char mesh_ifs[][32], int max_mesh, int *nifs)
{
	char *argv[] = { "uci", "show", "wireless", NULL };
	int pipefd[2];
	pid_t pid;
	FILE *fp;
	char line[512];
	int status;

	if (pipe(pipefd) < 0)
		return -1;
	pid = fork();
	if (pid < 0) {
		close(pipefd[0]);
		close(pipefd[1]);
		return -1;
	}
	if (pid == 0) {
		dup2(pipefd[1], STDOUT_FILENO);
		close(pipefd[0]);
		close(pipefd[1]);
		execvp(argv[0], argv);
		_exit(127);
	}
	close(pipefd[1]);
	fp = fdopen(pipefd[0], "r");
	if (!fp) {
		close(pipefd[0]);
		waitpid(pid, &status, 0);
		return -1;
	}
	while (fgets(line, sizeof(line), fp)) {
		line[strcspn(line, "\n")] = '\0';
		tally_uci_show_mode_line(line, nap, nmesh, mesh_ifs, max_mesh, nifs);
	}
	fclose(fp);
	waitpid(pid, &status, 0);
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
		return -1;
	return 0;
}

static int parse_config_option(const char *line, const char *name,
			       char *out, size_t outlen)
{
	const char *p = line;
	size_t nlen = strlen(name);

	while (*p == ' ' || *p == '\t')
		p++;
	if (strncmp(p, "option ", 7) != 0)
		return -1;
	p += 7;
	while (*p == ' ' || *p == '\t')
		p++;
	if (strncmp(p, name, nlen) != 0)
		return -1;
	p += nlen;
	if (*p != ' ' && *p != '\t')
		return -1;
	while (*p == ' ' || *p == '\t')
		p++;
	if (*p == '\'' || *p == '"') {
		char q = *p++;
		size_t i = 0;

		while (*p && *p != q && i + 1 < outlen)
			out[i++] = *p++;
		out[i] = '\0';
		return 0;
	}
	{
		size_t i = 0;

		while (*p && *p != ' ' && *p != '\t' && *p != '\n' && i + 1 < outlen)
			out[i++] = *p++;
		out[i] = '\0';
	}
	return out[0] ? 0 : -1;
}

static int radio_disabled_lookup(char names[][32], const int *dis, int n,
				 const char *radio)
{
	int i;

	if (!radio || !radio[0])
		return 0;
	for (i = 0; i < n; i++) {
		if (!strcmp(names[i], radio))
			return dis[i];
	}
	return 0;
}

static int count_from_wireless_file(const char *path, int *nap, int *nmesh,
				    char mesh_ifs[][32], int max_mesh, int *nifs)
{
	FILE *f;
	char line[256];
	char kind = 0;
	char name[32] = "", mode[16] = "", disabled[8] = "";
	char ifname[64] = "", device[64] = "";
	char radio_names[16][32];
	int radio_dis[16];
	int nrad = 0;

	f = fopen(path, "r");
	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		const char *p = line;

		while (*p == ' ' || *p == '\t')
			p++;
		if (!strncmp(p, "config ", 7)) {
			if (kind == 'i' && mode[0] && atoi(disabled) == 0 &&
			    !radio_disabled_lookup(radio_names, radio_dis, nrad, device)) {
				int is_ap = !strcmp(mode, "ap");
				int is_mesh = !strcmp(mode, "mesh");

				if (is_ap)
					(*nap)++;
				if (is_mesh) {
					(*nmesh)++;
					if (ifname[0] && *nifs < max_mesh) {
						snprintf(mesh_ifs[*nifs], 32, "%s", ifname);
						(*nifs)++;
					}
				}
			}
			if (kind == 'd' && name[0] && nrad < 16) {
				snprintf(radio_names[nrad], 32, "%s", name);
				radio_dis[nrad] = atoi(disabled) != 0;
				nrad++;
			}
			kind = 0;
			name[0] = mode[0] = disabled[0] = ifname[0] = device[0] = '\0';
			if (strstr(p, "wifi-device")) {
				const char *q = strchr(p, '\'');
				kind = 'd';
				if (q)
					sscanf(q + 1, "%31[^']", name);
			} else if (strstr(p, "wifi-iface")) {
				kind = 'i';
			}
			continue;
		}
		if (kind == 'd')
			parse_config_option(p, "disabled", disabled, sizeof(disabled));
		if (kind == 'i') {
			parse_config_option(p, "mode", mode, sizeof(mode));
			parse_config_option(p, "disabled", disabled, sizeof(disabled));
			parse_config_option(p, "ifname", ifname, sizeof(ifname));
			parse_config_option(p, "device", device, sizeof(device));
		}
	}
	if (kind == 'i' && mode[0] && atoi(disabled) == 0 &&
	    !radio_disabled_lookup(radio_names, radio_dis, nrad, device)) {
		if (!strcmp(mode, "ap"))
			(*nap)++;
		if (!strcmp(mode, "mesh")) {
			(*nmesh)++;
			if (ifname[0] && *nifs < max_mesh) {
				snprintf(mesh_ifs[*nifs], 32, "%s", ifname);
				(*nifs)++;
			}
		}
	}
	fclose(f);
	return 0;
}

static int count_enabled_ap_mesh_ifaces(int *ap_out, int *mesh_out,
				       char mesh_ifs[][32], int max_mesh)
{
	int nap = 0, nmesh = 0, nifs = 0;

	if (ap_out)
		*ap_out = 0;
	if (mesh_out)
		*mesh_out = 0;
	if (count_from_uci_show_stream(&nap, &nmesh, mesh_ifs, max_mesh, &nifs) != 0 ||
	    nap + nmesh == 0) {
		nap = nmesh = nifs = 0;
		memset(mesh_ifs, 0, sizeof(mesh_ifs[0]) * (size_t)max_mesh);
		count_from_wireless_file("/etc/config/wireless",
					 &nap, &nmesh, mesh_ifs, max_mesh, &nifs);
	}
	if (ap_out)
		*ap_out = nap;
	if (mesh_out)
		*mesh_out = nmesh;
	return nap + nmesh;
}

static int hostapd_object_enabled(const char *obj)
{
	char name[128];
	char out[2048];
	char *argv[] = { "ubus", "call", name, "get_status", NULL };

	if (!obj || !obj[0] || strlen(obj) >= sizeof(name))
		return 0;
	snprintf(name, sizeof(name), "%s", obj);
	if (mesh_run_capture(argv, out, sizeof(out)) != 0)
		return 0;
	if (strstr(out, "ENABLED"))
		return 1;
	return 0;
}

/* What the kernel says about an AP vif, not what hostapd says: on
 * mt7996e a BSS that hostapd reports ENABLED can be left with no SSID,
 * no channel and operstate down. */
static int ap_vif_is_live(const char *ifname)
{
	char path[96], state[16] = "", info[2048];
	char *argv[] = { "iw", "dev", (char *)ifname, "info", NULL };
	FILE *f;

	snprintf(path, sizeof(path), "/sys/class/net/%s/operstate", ifname);
	f = fopen(path, "r");
	if (!f)
		return 0;
	if (!fgets(state, sizeof(state), f))
		state[0] = '\0';
	fclose(f);
	if (strncmp(state, "up", 2) != 0)
		return 0;
	if (mesh_run_capture(argv, info, sizeof(info)) != 0)
		return 0;
	return strstr(info, "\tssid ") && strstr(info, "channel ");
}

/* Count the hostapd BSSes that are ENABLED and live in the kernel. Those
 * that are ENABLED but dark are listed in dark[], by ifname. */
static int count_hostapd_live(char dark[][32], int *ndark)
{
	char raw[16384];
	char *argv[] = { "ubus", "list", NULL };
	char *p, *line;
	int ready = 0;

	*ndark = 0;
	if (mesh_run_capture(argv, raw, sizeof(raw)) != 0)
		return 0;
	p = raw;
	while ((line = strsep(&p, "\n")) != NULL) {
		if (strncmp(line, "hostapd.", 8) != 0)
			continue;
		if (!hostapd_object_enabled(line))
			continue;
		if (ap_vif_is_live(line + 8))
			ready++;
		else if (*ndark < WIFI_DARK_MAX)
			snprintf(dark[(*ndark)++], 32, "%s", line + 8);
	}
	return ready;
}

/* The wifi device (radio0, ...) that owns an ifname, from the top level
 * keys and the "ifname" entries in `ubus call network.wireless status`. */
static int radio_of_ifname(const char *ifname, char *radio, size_t len)
{
	static char buf[65536];
	char *argv[] = { "ubus", "call", "network.wireless", "status", NULL };
	char want[80], cur[32] = "";
	char *p, *line;

	snprintf(want, sizeof(want), "\"ifname\": \"%s\"", ifname);
	if (mesh_run_capture(argv, buf, sizeof(buf)) != 0)
		return -1;
	p = buf;
	while ((line = strsep(&p, "\n")) != NULL) {
		if (line[0] == '\t' && line[1] == '"') {
			char *q = strchr(line + 2, '"');

			if (q && !strncmp(q, "\": {", 3)) {
				*q = '\0';
				snprintf(cur, sizeof(cur), "%s", line + 2);
			}
		}
		if (cur[0] && strstr(line, want)) {
			snprintf(radio, len, "%s", cur);
			return 0;
		}
	}
	return -1;
}

/* Full down and up of the radio that carries ifname, the same recovery
 * the dark AP check uses. Returns 0 if it was done. */
int mesh_restart_radio_of_iface(struct mesh_ctx *ctx, const char *ifname)
{
	char radio[32];
	char *dn[] = { "wifi", "down", radio, NULL };
	char *up[] = { "wifi", "up", radio, NULL };

	if (radio_of_ifname(ifname, radio, sizeof(radio)) != 0) {
		mesh_log_warn(ctx, "wifi: cannot restart the radio of [ %s ]: its radio is unknown", ifname);
		return -1;
	}
	mesh_log_notice(ctx, "wifi: full down and up of [ %s ] (interface [ %s ])", radio, ifname);
	mesh_run_capture(dn, NULL, 0);
	mesh_run_capture(up, NULL, 0);
	return 0;
}

/* Full down and up of the radio of each dark AP vif, once. A cooldown
 * stops this looping when the vif stays dark. Returns 0 if it was done. */
static int recover_dark_aps(struct mesh_ctx *ctx, char dark[][32], int ndark)
{
	static time_t last;
	struct timespec ts;
	char radios[WIFI_DARK_MAX][32];
	int nrad = 0, i, j;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	if (last && ts.tv_sec - last < WIFI_DARK_COOLDOWN_S) {
		mesh_log_warn(ctx, "wifi: AP vif [ %s ] is dark but a radio recovery was done %ld s ago - not repeating it",
			      dark[0], (long)(ts.tv_sec - last));
		return -1;
	}
	for (i = 0; i < ndark; i++) {
		char radio[32];

		if (radio_of_ifname(dark[i], radio, sizeof(radio)) != 0) {
			mesh_log_warn(ctx, "wifi: AP vif [ %s ] is dark and its radio is unknown", dark[i]);
			continue;
		}
		for (j = 0; j < nrad; j++)
			if (!strcmp(radios[j], radio))
				break;
		if (j == nrad)
			snprintf(radios[nrad++], 32, "%s", radio);
		mesh_log_warn(ctx, "wifi: AP vif [ %s ] on [ %s ] is ENABLED in hostapd but dark in the kernel (no SSID or channel)",
			      dark[i], radio);
	}
	if (!nrad)
		return -1;
	last = ts.tv_sec;
	for (i = 0; i < nrad; i++) {
		char *dn[] = { "wifi", "down", radios[i], NULL };
		char *up[] = { "wifi", "up", radios[i], NULL };

		mesh_log_notice(ctx, "wifi: recovering dark AP vif with a full down and up of [ %s ]", radios[i]);
		mesh_run_capture(dn, NULL, 0);
		mesh_run_capture(up, NULL, 0);
	}
	return 0;
}

struct wifi_wait {
	int expected_ap, expected_mesh;
	int ready_ap, ready_mesh;
	int ndark;
	char dark[WIFI_DARK_MAX][32];
};

/* One wait for every enabled AP and mesh vif to be live: 0 when they
 * are, -1 on timeout, 1 when an AP stays ENABLED in hostapd but dark in
 * the kernel (no point waiting out the 30 s for that). */
static int wait_wifi_pass(struct mesh_ctx *ctx, struct wifi_wait *w)
{
	char mesh_ifs[MESH11SD_MAX_IFACES][32];
	int tries, i, dark_polls = 0;

	memset(w, 0, sizeof(*w));
	for (tries = 0; tries < WIFI_ENABLED_WAIT_TRIES; tries++) {
		if (tries > 0)
			usleep(WIFI_ENABLED_POLL_US);
		memset(mesh_ifs, 0, sizeof(mesh_ifs));
		w->expected_ap = w->expected_mesh = 0;
		count_enabled_ap_mesh_ifaces(&w->expected_ap, &w->expected_mesh,
					     mesh_ifs, MESH11SD_MAX_IFACES);
		if (w->expected_ap + w->expected_mesh <= 0)
			continue;
		w->ready_ap = count_hostapd_live(w->dark, &w->ndark);
		w->ready_mesh = 0;
		for (i = 0; i < MESH11SD_MAX_IFACES && mesh_ifs[i][0]; i++) {
			if (mesh_iface_is_ready(mesh_ifs[i]))
				w->ready_mesh++;
		}
		/* If UCI has no ifname yet, fall back to the live mesh iflist */
		if (w->expected_mesh > 0 && !mesh_ifs[0][0]) {
			mesh_get_mesh_iflist(ctx);
			for (i = 0; i < ctx->iflist_count; i++) {
				if (mesh_iface_is_ready(ctx->iflist[i]))
					w->ready_mesh++;
			}
		}
		if (w->ready_ap >= w->expected_ap &&
		    w->ready_mesh >= w->expected_mesh)
			return 0;
		dark_polls = w->ndark ? dark_polls + 1 : 0;
		if (dark_polls >= WIFI_DARK_POLLS)
			return 1;
	}
	return -1;
}

int mesh_wait_for_wifi_enabled(struct mesh_ctx *ctx)
{
	struct wifi_wait w;
	int rc = wait_wifi_pass(ctx, &w);

	/* A dark AP vif is recovered once. If it is still dark after that,
	 * say so and leave it: a power cycle may be needed. */
	if (rc > 0 && recover_dark_aps(ctx, w.dark, w.ndark) == 0) {
		rc = wait_wifi_pass(ctx, &w);
		if (rc > 0)
			mesh_log_warn(ctx, "wifi: AP vif [ %s ] is still dark after the radio down and up - the radio firmware may be stuck and a power cycle may be needed",
				      w.dark[0]);
	}
	if (w.expected_ap + w.expected_mesh <= 0)
		mesh_log_info(ctx, "wifi: no enabled AP/mesh interfaces to wait for");
	else if (rc == 0)
		mesh_log_info(ctx, "wifi: all %d AP/mesh interfaces ENABLED",
			      w.expected_ap + w.expected_mesh);
	else
		mesh_log_info(ctx,
			      "wifi: timed out waiting for AP/mesh ENABLED (%d/%d AP, %d/%d mesh ready)",
			      w.ready_ap, w.expected_ap, w.ready_mesh, w.expected_mesh);
	sleep(WIFI_ENABLED_SETTLE_S);
	return rc == 0 ? 0 : -1;
}

/* After mesh11sd itself reloaded network or wifi, or attached the vxlan:
 * netifd may reconfigure the wifi a moment later, so give it that moment
 * and then check every AP vif is live (recovering a dark one once). */
void mesh_wifi_check_after(struct mesh_ctx *ctx, const char *why)
{
	char mesh_ifs[MESH11SD_MAX_IFACES][32];
	int nap = 0, nmesh = 0;

	count_enabled_ap_mesh_ifaces(&nap, &nmesh, mesh_ifs, MESH11SD_MAX_IFACES);
	if (nap + nmesh <= 0)
		return;		/* no wifi on this node */
	mesh_log_debug(ctx, "%s: checking the wifi vifs", why);
	sleep(WIFI_AFTER_RELOAD_S);
	mesh_wait_for_wifi_enabled(ctx);
}

int mesh_radiophy(const char *radio_or_section, char *phy_out, size_t phy_len)
{
	char section[128];
	char phy[64], path[256];
	char base_path[256], fullpath[512], phy_dir[576];
	char listing[1024];
	char *slash;
	int phy_count = 0;
	char only[32] = "";
	char first[32] = "";
	char suffix[16] = "";

	phy_out[0] = '\0';
	if (!radio_or_section || !radio_or_section[0])
		return -1;
	if (!strncmp(radio_or_section, "wireless.", 9))
		snprintf(section, sizeof(section), "%s", radio_or_section);
	else
		snprintf(section, sizeof(section), "wireless.%s", radio_or_section);

	{
		char check[8];
		if (mesh_uci_get(section, check, sizeof(check)) != 0)
			return -1;
	}
	snprintf(phy, sizeof(phy), "%s.phy", section);
	if (mesh_uci_get(phy, phy_out, phy_len) == 0 && phy_out[0])
		return 0;
	{
		char path_opt[160];
		snprintf(path_opt, sizeof(path_opt), "%s.path", section);
		if (mesh_uci_get(path_opt, path, sizeof(path)) != 0 || !path[0])
			return -1;
	}

	/* strip +N, keeping N to pick the phy on a multi-phy device */
	snprintf(base_path, sizeof(base_path), "%s", path);
	slash = strchr(base_path, '+');
	if (slash) {
		*slash = '\0';
		snprintf(suffix, sizeof(suffix), "%s", slash + 1);
	}

	if (!strncmp(base_path, "platform/", 9))
		snprintf(fullpath, sizeof(fullpath), "/sys/devices/%s", base_path);
	else
		snprintf(fullpath, sizeof(fullpath), "/sys/devices/platform/%s", base_path);

	snprintf(phy_dir, sizeof(phy_dir), "%s/ieee80211", fullpath);
	{
		char *lsargv[] = { "ls", phy_dir, NULL };
		if (mesh_run_capture(lsargv, listing, sizeof(listing)) != 0)
			return -1;
	}
	{
		char *p = listing, *tok;
		while ((tok = strsep(&p, " \n\t")) != NULL) {
			if (!strncmp(tok, "phy", 3)) {
				phy_count++;
				snprintf(only, sizeof(only), "%s", tok);
				if (!first[0])
					snprintf(first, sizeof(first), "%s", tok);
			}
		}
	}
	if (phy_count == 1) {
		snprintf(phy_out, phy_len, "%s", only);
		return 0;
	}
	if (phy_count > 1) {
		/*
		 * Several phys on one device (e.g. MT7986 wmac): the +N path
		 * suffix names phyN. Otherwise use the first phy, as v7 does.
		 */
		char want[64], want_dir[640];
		struct stat st;

		if (suffix[0]) {
			snprintf(want, sizeof(want), "phy%s", suffix);
			snprintf(want_dir, sizeof(want_dir), "%s/%s", phy_dir, want);
			if (stat(want_dir, &st) == 0) {
				snprintf(phy_out, phy_len, "%s", want);
				return 0;
			}
		}
		snprintf(phy_out, phy_len, "%s", first);
		return 0;
	}
	return -1;
}

static int wiphy_index(const char *name)
{
	return atoi(name + 3);
}

int mesh_get_wiphys(struct mesh_ctx *ctx)
{
	char show[8192];
	char *p, *line;
	DIR *d;
	struct dirent *de;
	int i, j;

	ctx->wiphy_count = 0;
	ctx->radio_count = 0;
	mesh_mkdir_p(MESH11SD_TMPDIR "/wiphys");
	mesh_mkdir_p(MESH11SD_TMPDIR "/radios");

	/*
	 * List phys from sysfs. `iw list` output is several KB per phy, so a
	 * fixed buffer would only see the first one on multi-phy devices.
	 */
	d = opendir("/sys/class/ieee80211");
	if (d) {
		while ((de = readdir(d)) != NULL) {
			if (strncmp(de->d_name, "phy", 3) != 0)
				continue;
			if (ctx->wiphy_count < MESH11SD_MAX_RADIOS) {
				snprintf(ctx->wiphys[ctx->wiphy_count],
					 sizeof(ctx->wiphys[0]), "%s", de->d_name);
				ctx->wiphy_count++;
			}
		}
		closedir(d);
	}
	/* highest index first, as v7's reversed `iw list` order */
	for (i = 0; i < ctx->wiphy_count; i++) {
		for (j = i + 1; j < ctx->wiphy_count; j++) {
			if (wiphy_index(ctx->wiphys[j]) > wiphy_index(ctx->wiphys[i])) {
				char tmp[16];
				snprintf(tmp, sizeof(tmp), "%s", ctx->wiphys[i]);
				snprintf(ctx->wiphys[i], sizeof(ctx->wiphys[0]), "%s", ctx->wiphys[j]);
				snprintf(ctx->wiphys[j], sizeof(ctx->wiphys[0]), "%s", tmp);
			}
		}
	}

	if (mesh_uci_show_filter("wireless", "wifi-device", show, sizeof(show)) == 0) {
		p = show;
		while ((line = strsep(&p, " \n")) != NULL) {
			char *dot = strchr(line, '.');
			char *eq = strchr(line, '=');
			if (!dot || !eq)
				continue;
			*eq = '\0';
			dot++;
			if (ctx->radio_count < MESH11SD_MAX_RADIOS) {
				snprintf(ctx->radios[ctx->radio_count],
					 sizeof(ctx->radios[0]), "%s", dot);
				ctx->radio_count++;
			}
		}
	}

	for (i = 0; i < ctx->wiphy_count; i++) {
		char info[131072];
		char *iargv[] = { "iw", "phy", ctx->wiphys[i], "info", NULL };
		char path[192];
		int mesh_capable = 1;
		int total_ifaces = 1;

		if (mesh_phy_info_has(ctx->wiphys[i], "mesh point"))
			mesh_capable = 0; /* v7: 0 means capable (grep -w -q exit) */
		else
			mesh_capable = 1;
		if (mesh_run_capture(iargv, info, sizeof(info)) == 0) {
			char *ti = strstr(info, "total <=");
			if (ti)
				sscanf(ti, "total <= %d", &total_ifaces);
		}
		snprintf(path, sizeof(path), "%s/wiphys/%s", MESH11SD_TMPDIR, ctx->wiphys[i]);
		{
			char content[256];
			snprintf(content, sizeof(content),
				 "wiphy=%s; mesh_capable=%d; total_ifaces=%d\n",
				 ctx->wiphys[i], mesh_capable, total_ifaces);
			mesh_file_write(path, content);
		}
		if (mesh_capable)
			mesh_log_info(ctx, "WARNING - radios on wiphy [ %s ] do not support mesh interfaces.",
				      ctx->wiphys[i]);
		mesh_log_debug(ctx, "Max number of VIFs on [ %s ] is [ %d ]",
			       ctx->wiphys[i], total_ifaces);
	}
	return 0;
}

int mesh_get_valid_channels(char *out, size_t outlen)
{
	/* Stream `iw list`: it is several KB per phy, so a fixed buffer
	 * would drop the later phys (and their bands) on multi-phy devices. */
	FILE *f;
	char line[512];
	size_t used = 0;

	out[0] = '\0';
	f = popen("iw list 2>/dev/null", "r");
	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		char *br;
		int ch;
		if (!strstr(line, "MHz [") || strstr(line, "disabled") ||
		    strstr(line, "radar detection"))
			continue;
		br = strchr(line, '[');
		if (!br)
			continue;
		if (sscanf(br, "[%d]", &ch) == 1 && used < outlen) {
			int n = snprintf(out + used, outlen - used, "%s%d",
					 used ? " " : "", ch);
			if (n < 0 || (size_t)n >= outlen - used)
				used = outlen; /* full: keep reading to drain the pipe */
			else
				used += (size_t)n;
		}
	}
	pclose(f);
	return 0;
}

int mesh_is_channel_valid(const char *band, const char *channel)
{
	int ch, start, end;
	char valid[1024];
	char needle[16];

	if (!band || !channel)
		return 1;
	ch = atoi(channel);
	if (!strcmp(band, "2g")) {
		start = 1;
		end = 13;
	} else if (!strcmp(band, "5g")) {
		start = 36;
		end = 177;
	} else if (!strcmp(band, "6g")) {
		start = 1;
		end = 233;
	} else if (!strcmp(band, "60g")) {
		start = 1;
		end = 8;
	} else {
		return 1;
	}
	if (ch < start || ch > end)
		return 1;
	if (mesh_get_valid_channels(valid, sizeof(valid)) != 0)
		return 1;
	snprintf(needle, sizeof(needle), "%d", ch);
	{
		char *p = valid, *tok;
		while ((tok = strsep(&p, " ")) != NULL) {
			if (!strcmp(tok, needle))
				return 0;
		}
	}
	return 1;
}

int mesh_refresh_bridgemac(struct mesh_ctx *ctx)
{
	char device[64];
	char status[16];
	char out[1024];
	char content[256];
	char *argv[] = { "ip", "link", "show", "dev", device, NULL };

	if (ctx->portal_detect == 3) {
		/* CPE: the mesh bridge is the wan device, br-wan (v7) */
		char key[96];
		snprintf(key, sizeof(key), "network.%s.device", ctx->auto_mesh_network);
		if (mesh_uci_get(key, device, sizeof(device)) != 0 || !device[0])
			snprintf(device, sizeof(device), "br-wan");
	} else if (mesh_uci_get("network.lan.device", device, sizeof(device)) != 0 || !device[0]) {
		char key[96];
		snprintf(key, sizeof(key), "network.%s.device", ctx->auto_mesh_network);
		if (mesh_uci_get(key, device, sizeof(device)) != 0 || !device[0])
			snprintf(device, sizeof(device), "br-lan");
	}
	snprintf(ctx->device, sizeof(ctx->device), "%s", device);
	mesh_wait_for_interface(ctx, device, status, sizeof(status));
	ctx->devicemac[0] = '\0';
	if (mesh_run_capture(argv, out, sizeof(out)) == 0) {
		char *p = out, *line;
		int take = 0;
		while ((line = strsep(&p, "\n")) != NULL) {
			/* v7: grep -A 1 "$device:" — match the ifname field
			 * ("2: br-lan:"), not a later "master br-lan" token
			 * on eth1/lan ports. */
			const char *q = line;
			int is_dev = 0;

			if (*q >= '0' && *q <= '9') {
				while (*q >= '0' && *q <= '9')
					q++;
				if (*q == ':') {
					q++;
					while (*q == ' ')
						q++;
					{
						size_t n = strlen(device);
						if (strncmp(q, device, n) == 0 &&
						    q[n] == ':')
							is_dev = 1;
					}
				}
			}
			if (is_dev)
				take = 1;
			else if (take && strstr(line, "link/ether")) {
				char *m = strstr(line, "link/ether ");
				if (m) {
					sscanf(m + 11, "%31s", ctx->devicemac);
					break;
				}
			} else if (take && line[0] && line[0] != ' ') {
				take = 0;
			}
		}
	}
	snprintf(content, sizeof(content),
		 "device=\"%s\" ; devicemac=\"%s\"\n", ctx->device, ctx->devicemac);
	mesh_file_write(MESH11SD_TMPDIR "/devicemac", content);
	return ctx->devicemac[0] ? 0 : -1;
}

int mesh_sys_setup(struct mesh_ctx *ctx)
{
	const char *dev = ctx->device[0] ? ctx->device : "br-lan";
	char path[192];
	FILE *f;

	mesh_refresh_bridgemac(ctx);
	dev = ctx->device[0] ? ctx->device : "br-lan";

#define WRITE_SYS(fmt, val) do { \
	snprintf(path, sizeof(path), fmt, val); \
	f = fopen(path, "w"); \
	if (f) { fputs("1\n", f); fclose(f); } \
} while (0)

	/* arp/ndp defaults matching v7 sys_setup (simplified critical set) */
	{
		const char *keys[] = {
			"/proc/sys/net/ipv4/conf/all/arp_accept",
			"/proc/sys/net/ipv4/conf/default/arp_accept",
			NULL
		};
		int i;
		for (i = 0; keys[i]; i++) {
			f = fopen(keys[i], "w");
			if (f) { fputs("1\n", f); fclose(f); }
		}
		snprintf(path, sizeof(path), "/proc/sys/net/ipv4/conf/%s/arp_accept", dev);
		f = fopen(path, "w");
		if (f) { fputs("1\n", f); fclose(f); }

		f = fopen("/proc/sys/net/ipv6/conf/all/forwarding", "w");
		if (f) { fputs("1\n", f); fclose(f); }
		f = fopen("/proc/sys/net/ipv6/conf/default/forwarding", "w");
		if (f) { fputs("1\n", f); fclose(f); }
		snprintf(path, sizeof(path), "/proc/sys/net/ipv6/conf/%s/forwarding", dev);
		f = fopen(path, "w");
		if (f) { fputs("1\n", f); fclose(f); }
		snprintf(path, sizeof(path), "/proc/sys/net/ipv6/conf/%s/accept_ra", dev);
		f = fopen(path, "w");
		if (f) { fputs("0\n", f); fclose(f); }
		f = fopen("/proc/sys/net/ipv6/conf/all/accept_ra", "w");
		if (f) { fputs("2\n", f); fclose(f); }
		f = fopen("/proc/sys/net/ipv6/conf/default/accept_ra", "w");
		if (f) { fputs("2\n", f); fclose(f); }
	}
#undef WRITE_SYS
	return 0;
}

int mesh_set_txpower_uci(struct mesh_ctx *ctx)
{
	char show[4096];
	char *p, *line;

	if (!ctx->txpower[0])
		return 0;
	if (mesh_uci_show_filter("wireless", "wifi-device", show, sizeof(show)) != 0)
		return -1;
	p = show;
	while ((line = strsep(&p, " \n")) != NULL) {
		char *eq = strchr(line, '=');
		char radio[64];
		char cur[32];
		char setline[128];
		if (!eq)
			continue;
		*eq = '\0';
		snprintf(radio, sizeof(radio), "%s", line);
		snprintf(cur, sizeof(cur), "%s.txpower", radio);
		if (mesh_uci_get(cur, cur, sizeof(cur)) != 0) {
			snprintf(setline, sizeof(setline), "set %s.txpower='%s'",
				 radio, ctx->txpower);
			mesh_uci_batch_line(setline);
		}
	}
	return 0;
}

/* First mesh interface that is up, as used by mesh11sd txpower. */
static const char *first_up_mesh_iface(struct mesh_ctx *ctx)
{
	char status[16];
	int i;

	mesh_get_mesh_iflist(ctx);
	for (i = 0; i < ctx->iflist_count; i++) {
		mesh_wait_for_interface(ctx, ctx->iflist[i], status, sizeof(status));
		if (strcmp(status, "down") != 0)
			return ctx->iflist[i];
	}
	return NULL;
}

/* Transmit power of ifname in whole dBm, or 0 if it cannot be read. */
static int read_txpower(const char *ifname)
{
	char out[256];
	char *argv[] = { "iw", "dev", (char *)ifname, "info", NULL };
	int current = 0;

	if (mesh_run_capture(argv, out, sizeof(out)) == 0) {
		char *tp = strstr(out, "txpower");

		if (tp)
			sscanf(tp, "txpower %d", &current);
	}
	return current;
}

/*
 * Set the mesh transmit power to dbm with iw. Used by mesh11sd txpower
 * and by config_reload when the txpower setup option has changed.
 * Nothing is written to UCI. Returns the power read back, or -1 if no
 * mesh interface is up.
 */
int mesh_apply_txpower(struct mesh_ctx *ctx, int dbm)
{
	const char *ifname = first_up_mesh_iface(ctx);
	char pwr[16];

	if (!ifname)
		return -1;
	snprintf(pwr, sizeof(pwr), "%d", dbm * 100);
	{
		char *argv[] = { "iw", "dev", (char *)ifname, "set", "txpower",
				 "fixed", pwr, NULL };
		mesh_run_capture(argv, NULL, 0);
	}
	return read_txpower(ifname);
}

int mesh_cli_txpower(struct mesh_ctx *ctx, const char *arg)
{
	const char *ifname;
	int current, new_power;

	printf("===========================================================================\n");
	printf("Change the mesh transmit power\n");
	ifname = first_up_mesh_iface(ctx);
	if (!ifname) {
		printf("    No mesh interfaces up\n");
		printf("===========================================================================\n\n");
		return 0;
	}
	current = read_txpower(ifname);
	if (!arg || !arg[0]) {
		printf("    Current TX power [ %d ] dBm \n", current);
		printf("    Usage: mesh11sd txpower [+|-] \n");
		printf("    where \"+\" increments by 3dBm and \"-\" decrements by 3dBm\n");
	} else if (!strcmp(arg, "+") || !strcmp(arg, "-")) {
		printf("    Previous TX power [ %d ] dBm \n", current);
		new_power = !strcmp(arg, "+") ? current + 3 : current - 3;
		current = mesh_apply_txpower(ctx, new_power);
		if (current < 0)
			current = 0;
		printf("\n    New TX power - [ %d ] dBm \n", current);
		snprintf(ctx->txpower, sizeof(ctx->txpower), "%d", current);
		mesh_uci_set("mesh11sd.setup.txpower", ctx->txpower);
	}
	printf("===========================================================================\n\n");
	return 0;
}

int mesh_cli_stations(struct mesh_ctx *ctx)
{
	char status[16];
	int i;

	mesh_get_mesh_iflist(ctx);
	printf("===========================================================================\n");
	for (i = 0; i < ctx->iflist_count; i++) {
		mesh_wait_for_interface(ctx, ctx->iflist[i], status, sizeof(status));
		if (!strcmp(status, "down"))
			continue;
		{
			char *argv[] = { "iw", "dev", ctx->iflist[i], "station", "dump", NULL };
			char out[16384];
			if (mesh_run_capture(argv, out, sizeof(out)) == 0)
				fputs(out, stdout);
			if (out[0] && out[strlen(out) - 1] != '\n')
				fputc('\n', stdout);
		}
	}
	printf("===========================================================================\n\n");
	return 0;
}

int mesh_cli_country(struct mesh_ctx *ctx, const char *code)
{
	char out[1024];
	char *argv[] = { "iw", "reg", "get", NULL };

	if (mesh_run_capture(argv, out, sizeof(out)) == 0) {
		char *p = strstr(out, "country");
		if (p) {
			char line[128];
			sscanf(p, "%127[^\n]", line);
			printf("%s\n", line);
		} else {
			fputs(out, stdout);
		}
	}
	if (!code || !code[0])
		return 0;
	if (ctx->commit_all) {
		printf("Unable to change regulatory domain. Auto config is committed - edit wireless config to change country settings.\n");
		return 1;
	}
	{
		char line[128];
		snprintf(line, sizeof(line), "set mesh11sd.setup.country='%s'", code);
		/* commit_single_change semantics */
		{
			char changes[4096];
			mesh_uci_changes("mesh11sd", changes, sizeof(changes));
			mesh_uci_revert("mesh11sd");
			mesh_uci_batch_line(line);
			mesh_uci_commit("mesh11sd");
			/* restore other uncommitted - simplified: re-apply changes lines */
			{
				char *p = changes, *ln;
				while ((ln = strsep(&p, "\n")) != NULL) {
					char setl[512];
					if (!ln[0] || strstr(ln, "country"))
						continue;
					snprintf(setl, sizeof(setl), "set %s", ln);
					mesh_uci_batch_line(setl);
				}
			}
		}
		snprintf(ctx->country, sizeof(ctx->country), "%s", code);
		printf("Country code set to [ %s ]. Restart or reboot for wireless to apply.\n", code);
	}
	return 0;
}

/* mesh11sd mesh_params: the effective values and where each came from. */
int mesh_cli_mesh_params(void)
{
	char line[160], key[96], user[64];
	FILE *f = fopen(MESH11SD_PARAMS_FILE, "r");

	if (!f) {
		printf("No mesh parameters yet, mesh11sd has not started\n");
		return 1;
	}
	while (fgets(line, sizeof(line), f)) {
		char *sp = strchr(line, ' ');

		if (!sp)
			continue;
		*sp++ = '\0';
		sp[strcspn(sp, "\n")] = '\0';
		snprintf(key, sizeof(key), "mesh11sd.mesh_params.%s", line);
		printf("%s [ %s ] %s\n", line, sp,
		       (mesh_uci_get(key, user, sizeof(user)) == 0 && user[0]) ?
		       "(config)" : "(auto)");
	}
	fclose(f);
	return 0;
}

int mesh_cli_mesh_rssi_threshold(struct mesh_ctx *ctx, const char *dir, int force)
{
	/* v7 mesh_rssi_threshold [+|-] [force]:
	 * Without force: lock file + iw set so only NEW plinks use the value.
	 * With force: write UCI, drop the lock, print "Forcing new threshold
	 * on all peers...". The daemon's check_mesh_params then applies the
	 * value and all_nodes_rssi_update restarts wifi ("Disconnecting nodes").
	 */
	char status[16];
	int i, current = 0, newv, new_current;
	char out[128];
	char *iface = NULL;

	mesh_get_mesh_iflist(ctx);
	printf("===========================================================================\n");
	printf("Change the mesh rssi threshold\n");
	for (i = 0; i < ctx->iflist_count; i++) {
		mesh_wait_for_interface(ctx, ctx->iflist[i], status, sizeof(status));
		if (!strcmp(status, "down"))
			continue;
		{
			char *argv[] = { "iw", "dev", ctx->iflist[i], "get", "mesh_param",
					 "mesh_rssi_threshold", NULL };
			if (mesh_run_capture(argv, out, sizeof(out)) == 0)
				current = atoi(out);
		}
		iface = ctx->iflist[i];
		break;
	}
	if (!dir || !dir[0]) {
		printf("    Current threshold for new connections [ %d ] dBm \n", current);
		printf("    Usage: mesh11sd mesh_rssi_threshold [+|-] [force]\n");
		printf("    where \"+\" increments by 3dBm and \"-\" decrements by 3dBm\n");
		printf("    The keyword \"force\" forces the new threshold on all peers\n");
	} else if (!strcmp(dir, "+") || !strcmp(dir, "-")) {
		char val[16];

		newv = !strcmp(dir, "+") ? current + 3 : current - 3;
		snprintf(val, sizeof(val), "%d", newv);
		printf("    Previous threshold [ %d ] dBm \n", current);
		if (!force) {
			mesh_file_write(MESH11SD_TMPDIR "/mesh_rssi_threshold", val);
			if (iface) {
				char *argv[] = { "iw", "dev", iface, "set", "mesh_param",
						 "mesh_rssi_threshold", val, NULL };
				mesh_run_capture(argv, NULL, 0);
			}
			mesh_uci_set("mesh11sd.mesh_params.mesh_rssi_threshold", val);
			mesh_param_set("mesh_rssi_threshold", val);
			new_current = newv;
			if (iface) {
				char *argv[] = { "iw", "dev", iface, "get", "mesh_param",
						 "mesh_rssi_threshold", NULL };
				if (mesh_run_capture(argv, out, sizeof(out)) == 0)
					new_current = atoi(out);
			}
		} else {
			mesh_uci_set("mesh11sd.mesh_params.mesh_rssi_threshold", val);
			mesh_param_set("mesh_rssi_threshold", val);
			printf("\n    Forcing new threshold on all peers...\n");
			unlink(MESH11SD_TMPDIR "/mesh_rssi_threshold");
			new_current = newv;
		}
		printf("\n    New threshold - [ %d ] dBm \n", new_current);
	}
	printf("===========================================================================\n\n");
	return 0;
}


/* v7 check_mesh_phantom: mpath next-hop 00:00:00:00:00:00 poisons HWMP — delete */
int mesh_check_mesh_phantom(struct mesh_ctx *ctx)
{
	int i;

	mesh_get_mesh_iflist(ctx);
	for (i = 0; i < ctx->iflist_count; i++) {
		char out[8192];
		char *argv[] = {
			"iw", "dev", ctx->iflist[i], "mpath", "dump", NULL
		};
		char *p, *line;
		char prev[96] = "";

		if (mesh_run_capture(argv, out, sizeof(out)) != 0)
			continue;
		p = out;
		while ((line = strsep(&p, "\n")) != NULL) {
			char dest[32], nexthop[32];
			char key[96];

			if (!line[0])
				continue;
			/* skip header */
			if (!strncmp(line, "DEST", 4) || strstr(line, "NEXT HOP"))
				continue;
			if (sscanf(line, "%31s %31s", dest, nexthop) != 2)
				continue;
			if (strlen(dest) != 17 || strlen(nexthop) != 17)
				continue;
			snprintf(key, sizeof(key), "%s,%s", dest, nexthop);
			if (prev[0] && !strcmp(prev, key))
				continue;
			snprintf(prev, sizeof(prev), "%s", key);
			if (strcmp(nexthop, "00:00:00:00:00:00") != 0)
				continue;
			mesh_log_info(ctx, "Phantom meshnode detected [%s] - deleting",
				      dest);
			{
				char *del[] = {
					"iw", "dev", ctx->iflist[i], "mpath", "del",
					dest, NULL
				};
				mesh_run_capture(del, NULL, 0);
			}
		}
	}
	return 0;
}
