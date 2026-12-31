/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "mesh11sd.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

void mesh_ctx_init(struct mesh_ctx *ctx, int is_daemon)
{
	memset(ctx, 0, sizeof(*ctx));
	ctx->debuglevel = 3;
	ctx->enabled = 1;
	ctx->checkinterval = 10;
	ctx->channel_tracking_checkinterval = 26; /* v7: checkinterval*8/3 */
	ctx->loop_interval_delta = 20;
	ctx->loop_interval = 10;
	ctx->loop_interval_factor = 1;
	ctx->max_log_entries = 500;
	ctx->interface_timeout = 10;
	ctx->portal_detect = 1;
	ctx->portal_detect_threshold = 5;
	ctx->mesh_path_cost = 65525;
	ctx->mesh_metric_threshold = 50;
	ctx->ssid_suffix_enable = 1;
	ctx->mesh_gate_encryption = 4;
	ctx->mesh_gate_enable = 1;
	ctx->vtun_gate_encryption = 4;
	ctx->mesh_node_mobility_level = 2;
	ctx->mesh_dtim_period = 2;
	ctx->mesh_beacon_interval = 25;
	ctx->mesh_rssi_threshold = -63;
	ctx->odhcpd_log_level = 3;
	ctx->mute = is_daemon ? 0 : 1;
	ctx->pid = getpid();
	snprintf(ctx->log_mountpoint, sizeof(ctx->log_mountpoint), "/tmp");
	snprintf(ctx->auto_mesh_band, sizeof(ctx->auto_mesh_band), "2g");
	ctx->channel_bandwidth_2g = 40;
	snprintf(ctx->auto_mesh_network, sizeof(ctx->auto_mesh_network), "lan");
	snprintf(ctx->mesh_basename, sizeof(ctx->mesh_basename), "m-11s-");
	snprintf(ctx->portal_channel, sizeof(ctx->portal_channel), "default");
	snprintf(ctx->tun_id, sizeof(ctx->tun_id), "69");
	snprintf(ctx->vtun_base_ssid, sizeof(ctx->vtun_base_ssid), "VTunnel");
	snprintf(ctx->detected_state, sizeof(ctx->detected_state), "peer");
	snprintf(ctx->last_state, sizeof(ctx->last_state), "initial");
	ctx->firstloop = 1;
	ctx->macfixup = 0;
	ctx->daemon_startup = 1;
	ctx->link_to_portal = 1;
	ctx->reboot_on_error = 0;
	ctx->reboot_on_wedge = 1;
	ctx->stop_on_error = 0;
	ctx->connect_show_all = 1;
	mesh_mkdir_p(MESH11SD_TMPDIR);
}


/*
 * Effective mesh parameters are kept in MESH11SD_PARAMS_FILE, one
 * "name value" line each, not staged in UCI. A later uci commit (by a
 * user, LuCI or a package's uci-defaults) then cannot write mesh11sd's
 * defaults into /etc/config/mesh11sd as if the user had chosen them.
 */
int mesh_param_get(const char *name, char *out, size_t outlen)
{
	char line[160], key[96];
	FILE *f;
	size_t n = strlen(name);

	if (outlen)
		out[0] = '\0';
	f = fopen(MESH11SD_PARAMS_FILE, "r");
	if (f) {
		while (fgets(line, sizeof(line), f)) {
			if (!strncmp(line, name, n) && line[n] == ' ') {
				line[strcspn(line, "\n")] = '\0';
				snprintf(out, outlen, "%s", line + n + 1);
				fclose(f);
				return 0;
			}
		}
		fclose(f);
	}
	snprintf(key, sizeof(key), "mesh11sd.mesh_params.%s", name);
	if (mesh_uci_get(key, out, outlen) == 0 && out[0])
		return 0;
	return -1;
}

/* val NULL removes the entry. */
void mesh_param_set(const char *name, const char *val)
{
	char line[160], tmp[] = MESH11SD_PARAMS_FILE ".new";
	FILE *in, *out;
	size_t n = strlen(name);

	mesh_mkdir_p(MESH11SD_TMPDIR);
	out = fopen(tmp, "w");
	if (!out)
		return;
	in = fopen(MESH11SD_PARAMS_FILE, "r");
	if (in) {
		while (fgets(line, sizeof(line), in))
			if (strncmp(line, name, n) || line[n] != ' ')
				fputs(line, out);
		fclose(in);
	}
	if (val)
		fprintf(out, "%s %s\n", name, val);
	fclose(out);
	rename(tmp, MESH11SD_PARAMS_FILE);
}

/* v7 check_config_params: keep the value in use (stash or config), else the default. */
static void mesh_param_default(struct mesh_ctx *ctx, const char *name, const char *def)
{
	char buf[64];

	if (mesh_param_get(name, buf, sizeof(buf)) != 0)
		snprintf(buf, sizeof(buf), "%s", def);
	mesh_param_set(name, buf);
	mesh_log_info(ctx, "option %s [ %s ]", name, buf);
}

static int parse_int_default(const char *s, int def)
{
	char *end;
	long v;

	if (!s || !s[0])
		return def;
	errno = 0;
	v = strtol(s, &end, 10);
	if (errno || end == s)
		return def;
	return (int)v;
}

static void hash_mesh_id(struct mesh_ctx *ctx, const char *raw)
{
	char full[80];
	char hash[72];
	const char *src = (raw && raw[0]) ? raw : "--__";
	size_t n;

	snprintf(ctx->auto_mesh_id_raw, sizeof(ctx->auto_mesh_id_raw), "%s", src);
	if (mesh_sha256_hex(src, hash, sizeof(hash)) != 0) {
		snprintf(ctx->auto_mesh_id, sizeof(ctx->auto_mesh_id), "%s", src);
		return;
	}
	/* v7: tail -c55 | head -c30 of the hex digest */
	n = strlen(hash);
	if (n > 55)
		n = 55;
	{
		size_t start = (n > 30) ? (n - 30) : 0;
		/* Actually: printf hash | tail -c55 | head -c30
		 * sha256 is 64 chars. tail -c55 takes last 55, head -c30 takes first 30 of those.
		 * start = 64-55 = 9, then 30 chars → hash[9..38]
		 */
		start = (strlen(hash) >= 55) ? (strlen(hash) - 55) : 0;
		snprintf(ctx->auto_mesh_id, sizeof(ctx->auto_mesh_id), "%.30s", hash + start);
	}
	(void)full;
}

static void hash_mesh_key(struct mesh_ctx *ctx, const char *raw_key)
{
	char seed[256];
	char hash[72];
	const char *default_suffix =
		"91b39a9b41e918e9bce1c8d5d7d3e071d6f1f8855a7c0214f687550177c5d5b8";

	if (!raw_key || !raw_key[0])
		snprintf(seed, sizeof(seed), "%s%s", ctx->auto_mesh_id, default_suffix);
	else
		snprintf(seed, sizeof(seed), "%s%s", ctx->auto_mesh_id, raw_key);
	/* v7: echo "$auto_mesh_id""$suffix" | sha256sum — newline in digest */
	if (mesh_sha256_hex_echo(seed, hash, sizeof(hash)) == 0)
		snprintf(ctx->auto_mesh_key, sizeof(ctx->auto_mesh_key), "%s", hash);
	else
		snprintf(ctx->auto_mesh_key, sizeof(ctx->auto_mesh_key), "%s", seed);
}

/* Number of wiphys, as v7 `iw list | grep -c Wiphy` */
static int count_wiphys(void)
{
	DIR *d = opendir("/sys/class/ieee80211");
	struct dirent *de;
	int n = 0;

	if (!d)
		return 0;
	while ((de = readdir(d)) != NULL)
		if (!strncmp(de->d_name, "phy", 3))
			n++;
	closedir(d);
	return n;
}

/* v7: uci show firewall | grep -w "name='<zone>'" */
static int firewall_zone_exists(const char *zone)
{
	char pat[64], out[1024];

	snprintf(pat, sizeof(pat), ".name='%s'", zone);
	if (mesh_uci_show_filter("firewall", pat, out, sizeof(out)) != 0)
		return 1;	/* cannot tell, keep the configured zone */
	return out[0] != '\0';
}

/* Copy an SSID base without spaces (they truncate on phones), at most
 * maxlen characters, as v7: tr -d " " | head -c maxlen */
static void ssid_base_copy(char *dst, size_t dstlen, const char *src, int maxlen)
{
	int i, j = 0;

	for (i = 0; src[i] && j < maxlen && (size_t)j < dstlen - 1; i++)
		if (src[i] != ' ')
			dst[j++] = src[i];
	dst[j] = '\0';
}

/*
 * v7 is_ipv4mask_valid, plus a CIDR prefix ("24" or "/24").
 * Writes the dotted mask to out. Returns 0 if valid, -1 if not.
 */
static int ipv4_mask_normalise(const char *in, char *out, size_t outlen)
{
	unsigned int a, b, c, d, mask;
	char extra;

	if (in[0] == '/')
		in++;
	if (strspn(in, "0123456789") == strlen(in) && strlen(in) <= 2) {
		int prefix = atoi(in);

		if (prefix < 1 || prefix > 30)
			return -1;
		mask = 0xffffffffu << (32 - prefix);
	} else {
		if (sscanf(in, "%u.%u.%u.%u%c", &a, &b, &c, &d, &extra) != 4 ||
		    a > 255 || b > 255 || c > 255 || d > 255)
			return -1;
		mask = (a << 24) | (b << 16) | (c << 8) | d;
		/* contiguous ones, and not /31 or /32 */
		if (mask == 0 || (~mask & (~mask + 1)) != 0 || (~mask) < 3)
			return -1;
	}
	snprintf(out, outlen, "%u.%u.%u.%u", mask >> 24, (mask >> 16) & 255,
		 (mask >> 8) & 255, mask & 255);
	return 0;
}

int mesh_ctx_load_setup(struct mesh_ctx *ctx)
{
	char buf[256];
	int saved_mute = ctx->mute;

	ctx->mute = ctx->mute; /* keep */
	mesh_write_to_syslog(ctx, "notice", "Reading configuration");

	if (mesh_uci_get("mesh11sd.setup.debuglevel", buf, sizeof(buf)) == 0)
		ctx->debuglevel = parse_int_default(buf, 3);
	else
		ctx->debuglevel = 3;
	if (mesh_uci_get("mesh11sd.setup.last_role", buf, sizeof(buf)) == 0)
		snprintf(ctx->last_role, sizeof(ctx->last_role), "%s", buf);
	else
		ctx->last_role[0] = '\0';
	if (ctx->debuglevel < 0)
		ctx->debuglevel = 0;
	if (ctx->debuglevel > 3)
		ctx->debuglevel = 3;

	if (mesh_uci_get("mesh11sd.setup.enabled", buf, sizeof(buf)) == 0)
		ctx->enabled = parse_int_default(buf, 1);
	else
		ctx->enabled = 1;
	mesh_log_info(ctx, "option enabled [ %d ]", ctx->enabled);

	/* v7: the log goes under log_mountpoint only if it is a mounted
	 * filesystem, else under /tmp. Nothing is created on flash. */
	ctx->log_mountpoint_wanted[0] = '\0';
	if (mesh_uci_get("mesh11sd.setup.log_mountpoint", buf, sizeof(buf)) != 0 || !buf[0])
		snprintf(buf, sizeof(buf), "/tmp");
	snprintf(ctx->log_mountpoint, sizeof(ctx->log_mountpoint), "%s", buf);
	if (!mesh_is_mountpoint(ctx->log_mountpoint)) {
		if (strcmp(ctx->log_mountpoint, "/tmp") != 0) {
			snprintf(ctx->log_mountpoint_wanted, sizeof(ctx->log_mountpoint_wanted),
				 "%s", ctx->log_mountpoint);
		}
		snprintf(ctx->log_mountpoint, sizeof(ctx->log_mountpoint), "/tmp");
		if (ctx->log_mountpoint_wanted[0])
			mesh_log_warn(ctx, "option log_mountpoint [ %s ] is not a mountpoint, logging to [ /tmp ]",
				      ctx->log_mountpoint_wanted);
	}
	{
		char logdir[192];
		snprintf(logdir, sizeof(logdir), "%s/mesh11sd", ctx->log_mountpoint);
		mesh_mkdir_p(logdir);
	}
	mesh_mkdir_p(MESH11SD_TMPDIR);
	mesh_log_info(ctx, "option log_mountpoint [ %s ]", ctx->log_mountpoint);

	if (mesh_uci_get("mesh11sd.setup.max_log_entries", buf, sizeof(buf)) == 0)
		ctx->max_log_entries = parse_int_default(buf, 500);
	else
		ctx->max_log_entries = 500;
	mesh_log_info(ctx, "option max_log_entries [ %d ]", ctx->max_log_entries);
	mesh_log_info(ctx, "option debuglevel [ %d ]", ctx->debuglevel);

	if (mesh_uci_get("mesh11sd.setup.checkinterval", buf, sizeof(buf)) == 0)
		ctx->checkinterval = parse_int_default(buf, 10);
	else
		ctx->checkinterval = 10;
	if (ctx->checkinterval < 10)
		ctx->checkinterval = 10;
	mesh_log_info(ctx, "option checkinterval [ %d ]", ctx->checkinterval);

	if (mesh_uci_get("mesh11sd.setup.loop_interval_delta", buf, sizeof(buf)) == 0)
		ctx->loop_interval_delta = parse_int_default(buf, 20);
	else
		ctx->loop_interval_delta = 20;
	mesh_log_info(ctx, "option loop_interval_delta [ %d ]", ctx->loop_interval_delta);

	if (mesh_uci_get("mesh11sd.setup.commit_all", buf, sizeof(buf)) == 0)
		ctx->commit_all = parse_int_default(buf, 0);
	else
		ctx->commit_all = 0;
	mesh_log_info(ctx, "option commit_all [ %d ]", ctx->commit_all);

	if (mesh_uci_get("mesh11sd.setup.portal_detect", buf, sizeof(buf)) == 0)
		ctx->portal_detect = parse_int_default(buf, 1);
	else
		ctx->portal_detect = 1;
	if (ctx->portal_detect == 2)
		ctx->portal_detect = 1;
	mesh_log_info(ctx, "option portal_detect [ %d ]", ctx->portal_detect);

	if (mesh_uci_get("mesh11sd.setup.portal_use_default_ipv4", buf, sizeof(buf)) == 0)
		ctx->portal_use_default_ipv4 = parse_int_default(buf, 0);
	else
		ctx->portal_use_default_ipv4 = 0;

	/* v7: default checkinterval*8/3 (10 → 26) */
	if (mesh_uci_get("mesh11sd.setup.channel_tracking_checkinterval",
			 buf, sizeof(buf)) == 0 && buf[0])
		ctx->channel_tracking_checkinterval = parse_int_default(
			buf, ctx->checkinterval * 8 / 3);
	else
		ctx->channel_tracking_checkinterval = ctx->checkinterval * 8 / 3;
	mesh_log_info(ctx, "option channel_tracking_checkinterval [ %d ]",
		      ctx->channel_tracking_checkinterval);

	if (mesh_uci_get("mesh11sd.setup.portal_detect_threshold", buf, sizeof(buf)) == 0)
		ctx->portal_detect_threshold = parse_int_default(buf, 5);
	else
		ctx->portal_detect_threshold = 5;
	if (ctx->portal_detect == 0)
		ctx->portal_detect_threshold = 0;

	if (mesh_uci_get("mesh11sd.setup.mesh_path_cost", buf, sizeof(buf)) == 0)
		ctx->mesh_path_cost = parse_int_default(buf, 65525);
	else
		ctx->mesh_path_cost = 65525;
	ctx->mesh_metric_threshold = 50;
	mesh_log_info(ctx, "option mesh_path_cost [ %d ]", ctx->mesh_path_cost);
	if (mesh_uci_get("mesh11sd.setup.mesh_metric_threshold", buf, sizeof(buf)) == 0)
		ctx->mesh_metric_threshold = parse_int_default(buf, 50);
	else
		ctx->mesh_metric_threshold = 50;
	mesh_log_info(ctx, "option mesh_metric_threshold [ %d ]", ctx->mesh_metric_threshold);

	if (mesh_uci_get("mesh11sd.setup.interface_timeout", buf, sizeof(buf)) == 0)
		ctx->interface_timeout = parse_int_default(buf, 10);
	else
		ctx->interface_timeout = 10;
	if (ctx->interface_timeout < 10)
		ctx->interface_timeout = 10;

	if (mesh_uci_get("mesh11sd.setup.auto_config", buf, sizeof(buf)) == 0)
		ctx->auto_config = parse_int_default(buf, 0);
	else
		ctx->auto_config = 0;
	if (ctx->auto_config > 2)
		ctx->auto_config = 1;
	mesh_log_info(ctx, "option auto_config [ %d ]", ctx->auto_config);

	if (mesh_uci_get("mesh11sd.setup.auto_mesh_id", buf, sizeof(buf)) != 0 || !buf[0])
		snprintf(buf, sizeof(buf), "--__");
	hash_mesh_id(ctx, buf);
	mesh_log_info(ctx, "auto_mesh_id hash [ %s ]", ctx->auto_mesh_id);

	if (mesh_uci_get("mesh11sd.setup.auto_mesh_band", buf, sizeof(buf)) == 0 && buf[0])
		snprintf(ctx->auto_mesh_band, sizeof(ctx->auto_mesh_band), "%s", buf);
	else
		snprintf(ctx->auto_mesh_band, sizeof(ctx->auto_mesh_band), "2g");
	{
		const char *ok[] = { "2g", "2g40", "5g", "6g", "60g", NULL };
		int i, good = 0;
		for (i = 0; ok[i]; i++)
			if (!strcmp(ctx->auto_mesh_band, ok[i]))
				good = 1;
		if (!good)
			snprintf(ctx->auto_mesh_band, sizeof(ctx->auto_mesh_band), "2g");
	}

	/* 2.4 GHz channel bandwidth, default 40 MHz. The old band value 2g40
	 * is accepted as 2g, with 40 MHz unless channel_bandwidth_2g says otherwise. */
	ctx->channel_bandwidth_2g = 40;
	if (mesh_uci_get("mesh11sd.setup.channel_bandwidth_2g", buf, sizeof(buf)) == 0 && buf[0]) {
		int bw = atoi(buf);

		if (bw == 20 || bw == 40)
			ctx->channel_bandwidth_2g = bw;
		else
			mesh_log_warn(ctx, "channel_bandwidth_2g [ %s ] is not 20 or 40, using 40", buf);
	}
	if (!strcmp(ctx->auto_mesh_band, "2g40"))
		snprintf(ctx->auto_mesh_band, sizeof(ctx->auto_mesh_band), "2g");
	mesh_log_info(ctx, "option auto_mesh_band [ %s ]", ctx->auto_mesh_band);
	mesh_log_info(ctx, "option channel_bandwidth_2g [ %d ]", ctx->channel_bandwidth_2g);

	if (mesh_uci_get("mesh11sd.setup.portal_channel", buf, sizeof(buf)) == 0 && buf[0])
		snprintf(ctx->portal_channel, sizeof(ctx->portal_channel), "%s", buf);
	else
		snprintf(ctx->portal_channel, sizeof(ctx->portal_channel), "default");

	/* v7: a decimal index of an existing wiphy, else ignored */
	ctx->mesh_phy_index[0] = '\0';
	if (mesh_uci_get("mesh11sd.setup.mesh_phy_index", buf, sizeof(buf)) == 0 && buf[0]) {
		if (strspn(buf, "0123456789") != strlen(buf) || strlen(buf) > 3)
			mesh_log_info(ctx, "option mesh_phy_index must be an integer - ignoring setup value of [ %s ]", buf);
		else if (atoi(buf) >= count_wiphys())
			mesh_log_info(ctx, "option mesh_phy_index is invalid, phy does not exist - ignoring setup value of [ %s ]", buf);
		else
			snprintf(ctx->mesh_phy_index, sizeof(ctx->mesh_phy_index), "%d", atoi(buf));
	}
	mesh_log_info(ctx, "option mesh_phy_index [ %s ]", ctx->mesh_phy_index);

	if (mesh_uci_get("mesh11sd.setup.mesh_multi_interfaces", buf, sizeof(buf)) == 0 &&
	    !strcmp(buf, "enabled"))
		ctx->mesh_multi_interfaces_enabled = 1;
	else
		ctx->mesh_multi_interfaces_enabled = 0;

	if (mesh_uci_get("mesh11sd.setup.country", buf, sizeof(buf)) == 0)
		snprintf(ctx->country, sizeof(ctx->country), "%s", buf);
	else
		ctx->country[0] = '\0';
	if (ctx->country[0])
		mesh_log_info(ctx, "option country [ %s ]", ctx->country);

	if (mesh_uci_get("mesh11sd.setup.auto_mesh_key", buf, sizeof(buf)) == 0)
		hash_mesh_key(ctx, buf);
	else
		hash_mesh_key(ctx, NULL);
	mesh_log_info(ctx, "option auto_mesh_key [ set ]");

	if (mesh_uci_get("mesh11sd.setup.auto_mesh_network", buf, sizeof(buf)) == 0 && buf[0])
		snprintf(ctx->auto_mesh_network, sizeof(ctx->auto_mesh_network), "%s", buf);
	else
		snprintf(ctx->auto_mesh_network, sizeof(ctx->auto_mesh_network), "lan");
	if (ctx->portal_detect != 3) {
		if (!strcmp(ctx->auto_mesh_network, "wan") ||
		    !strcmp(ctx->auto_mesh_network, "wan6"))
			snprintf(ctx->auto_mesh_network, sizeof(ctx->auto_mesh_network), "lan");
	} else if (!strcmp(ctx->auto_mesh_network, "lan")) {
		snprintf(ctx->auto_mesh_network, sizeof(ctx->auto_mesh_network), "wan");
	}
	/* v7: fall back to lan if there is no firewall zone of that name */
	if (!firewall_zone_exists(ctx->auto_mesh_network)) {
		mesh_log_warn(ctx, "network zone [ %s ] does not exist", ctx->auto_mesh_network);
		snprintf(ctx->auto_mesh_network, sizeof(ctx->auto_mesh_network), "lan");
	}
	mesh_log_info(ctx, "option auto_mesh_network [ %s ]", ctx->auto_mesh_network);

	if (mesh_uci_get("mesh11sd.setup.mesh_basename", buf, sizeof(buf)) == 0 && buf[0]) {
		char cleaned[32];
		int j = 0, i;
		for (i = 0; buf[i] && j < 4; i++) {
			if (isalnum((unsigned char)buf[i]))
				cleaned[j++] = (char)tolower((unsigned char)buf[i]);
		}
		cleaned[j] = '\0';
		snprintf(ctx->mesh_basename, sizeof(ctx->mesh_basename), "m-%s-", cleaned);
	} else {
		snprintf(ctx->mesh_basename, sizeof(ctx->mesh_basename), "m-11s-");
	}

	if (mesh_uci_get("mesh11sd.setup.ssid_suffix_enable", buf, sizeof(buf)) == 0)
		ctx->ssid_suffix_enable = parse_int_default(buf, 1);
	else
		ctx->ssid_suffix_enable = 1;

	/* keep_system_ssids 1: leave the AP SSIDs from the wireless config
	 * alone (v7 did this implicitly unless the SSID was OpenWrt). */
	if (mesh_uci_get("mesh11sd.setup.keep_system_ssids", buf, sizeof(buf)) == 0)
		ctx->keep_system_ssids = parse_int_default(buf, 0) > 0 ? 1 : 0;
	else
		ctx->keep_system_ssids = 0;
	mesh_log_info(ctx, "option keep_system_ssids [ %d ]", ctx->keep_system_ssids);

	/* A set mesh_gate_base_ssid is always used, as v7. Unset: MeshGate,
	 * or nothing (keep the existing SSIDs) when keep_system_ssids is 1. */
	ctx->mesh_gate_base_ssid[0] = '\0';
	if (mesh_uci_get("mesh11sd.setup.mesh_gate_base_ssid", buf, sizeof(buf)) == 0)
		ssid_base_copy(ctx->mesh_gate_base_ssid, sizeof(ctx->mesh_gate_base_ssid),
			       buf, ctx->ssid_suffix_enable ? 22 : 30);
	if (ctx->mesh_gate_base_ssid[0]) {
		mesh_log_info(ctx, "option mesh_gate_base_ssid [ %s ]", ctx->mesh_gate_base_ssid);
		if (ctx->keep_system_ssids)
			mesh_log_notice(ctx, "option keep_system_ssids is ignored because mesh_gate_base_ssid is set");
	} else if (ctx->keep_system_ssids) {
		mesh_log_info(ctx, "option mesh_gate_base_ssid [ Not Set ] Keeping system SSIDs");
	} else {
		snprintf(ctx->mesh_gate_base_ssid, sizeof(ctx->mesh_gate_base_ssid), "MeshGate");
		mesh_log_info(ctx, "option mesh_gate_base_ssid [ Not Set ] Using default");
	}

	{
		const char *wpad_full[] = {
			"wpad-mbedtls", "wpad-wolfssl", "wpad-openssl", NULL
		};
		const char *wpad_mesh[] = {
			"wpad-mesh-mbedtls", "wpad-mesh-wolfssl", "wpad-mesh-openssl",
			"wpad-mbedtls", "wpad-wolfssl", "wpad-openssl", NULL
		};
		int flags[8] = {0};
		int no_full = mesh_check_package_any(wpad_full, flags);

		ctx->wpad_no_owe = 0;
		ctx->wpad_no_full = no_full;
		if (mesh_uci_get("mesh11sd.setup.mesh_gate_encryption", buf, sizeof(buf)) == 0)
			ctx->mesh_gate_encryption = parse_int_default(buf, 4);
		else
			ctx->mesh_gate_encryption = 4;
		if (no_full) {
			int no_mesh = mesh_check_package_any(wpad_mesh, NULL);
			if (no_mesh)
				ctx->mesh_gate_encryption = 0;
			else
				ctx->wpad_no_owe = 1;	/* mesh only wpad: no OWE */
		}
		if (ctx->wpad_no_owe && (ctx->mesh_gate_encryption == 0 ||
					 ctx->mesh_gate_encryption == 4))
			mesh_log_err(ctx, "option mesh_gate_encryption [ %d ] needs OWE, which the installed mesh only wpad does not support. Install a full version of wpad",
				     ctx->mesh_gate_encryption);
		if (ctx->mesh_gate_encryption == 4 && no_full)
			ctx->mesh_gate_encryption = 0;
	}
	if (ctx->mesh_gate_encryption >= 0 && ctx->mesh_gate_encryption <= 4)
		mesh_log_info(ctx, "option mesh_gate_encryption [ %d ]", ctx->mesh_gate_encryption);
	else
		mesh_log_err(ctx, "option mesh_gate_encryption must be 0 (none/owe_transition), 1 (sae, aka wpa3), 2 (sae-mixed, aka wpa2/wpa3), 3 (psk2, aka wpa2) or 4 (owe)");

	if (mesh_uci_get("mesh11sd.setup.mesh_gate_key", buf, sizeof(buf)) == 0)
		snprintf(ctx->mesh_gate_key, sizeof(ctx->mesh_gate_key), "%s", buf);
	else
		ctx->mesh_gate_key[0] = '\0';
	if (ctx->mesh_gate_encryption == 4)
		snprintf(ctx->mesh_gate_key, sizeof(ctx->mesh_gate_key), "owe_null_key");
	if (ctx->mesh_gate_key[0] && strlen(ctx->mesh_gate_key) < 8 &&
	    ctx->mesh_gate_encryption != 4) {
		mesh_log_err(ctx, "mesh_gate_key is too short, it must be 8 or more characters");
		ctx->mesh_gate_key[0] = '\0';
	}
	mesh_log_info(ctx, "option mesh_gate_key [ %s ]",
		      ctx->mesh_gate_key[0] ? "set" : "unset");

	{
		const char *vx[] = { "ip-full", "vxlan", NULL };
		int flags[2] = {1, 1};
		mesh_check_package_any(vx, flags);
		ctx->vtun_deps_missing = !(flags[0] == 0 && flags[1] == 0);
		if (flags[0] == 0 && flags[1] == 0) {
			if (mesh_uci_get("mesh11sd.setup.vtun_enable", buf, sizeof(buf)) == 0)
				ctx->vtun_enable = parse_int_default(buf, 1);
			else
				ctx->vtun_enable = 1;
			if (ctx->vtun_enable > 1)
				ctx->vtun_enable = 1;
		} else {
			ctx->vtun_enable = 0;
			mesh_log_info(ctx, "option vtun_enable is disabled because required dependencies [ ip-full vxlan ] are not met");
		}
	}
	/* tun_id is the vxlan id and part of the interface names. v7 changes
	 * a leading zero to 42 (069 becomes 4269). It must be a number. */
	if (mesh_uci_get("mesh11sd.setup.tun_id", buf, sizeof(buf)) != 0 || !buf[0])
		snprintf(buf, sizeof(buf), "69");
	if (buf[0] == '0') {
		char fixed[16];

		snprintf(fixed, sizeof(fixed), "42%.9s", buf + 1);
		mesh_log_warn(ctx, "option tun_id [ %s ] has a leading zero, using [ %s ]", buf, fixed);
		snprintf(buf, sizeof(buf), "%s", fixed);
	}
	if (strspn(buf, "0123456789") != strlen(buf) || strlen(buf) > 8) {
		mesh_log_err(ctx, "option tun_id [ %s ] must be a number of up to 8 digits, using [ 69 ]", buf);
		snprintf(buf, sizeof(buf), "69");
	}
	snprintf(ctx->tun_id, sizeof(ctx->tun_id), "%s", buf);
	mesh_log_info(ctx, "option tun_id [ %s ]", ctx->tun_id);

	/* v7: VTunnel if unset; spaces stripped, max 22 (30 without suffix) */
	ctx->vtun_base_ssid[0] = '\0';
	if (mesh_uci_get("mesh11sd.setup.vtun_base_ssid", buf, sizeof(buf)) == 0)
		ssid_base_copy(ctx->vtun_base_ssid, sizeof(ctx->vtun_base_ssid),
			       buf, ctx->ssid_suffix_enable ? 22 : 30);
	if (!ctx->vtun_base_ssid[0])
		snprintf(ctx->vtun_base_ssid, sizeof(ctx->vtun_base_ssid), "VTunnel");
	mesh_log_info(ctx, "option vtun_base_ssid [ %s ]", ctx->vtun_base_ssid);

	if (mesh_uci_get("mesh11sd.setup.vtun_gate_encryption", buf, sizeof(buf)) == 0)
		ctx->vtun_gate_encryption = parse_int_default(buf, 4);
	else
		ctx->vtun_gate_encryption = 4;
	/* Same wpad checks as mesh_gate_encryption */
	if (ctx->wpad_no_owe && (ctx->vtun_gate_encryption == 0 ||
				 ctx->vtun_gate_encryption == 4))
		mesh_log_err(ctx, "option vtun_gate_encryption [ %d ] needs OWE, which the installed mesh only wpad does not support. Install a full version of wpad",
			     ctx->vtun_gate_encryption);
	if (ctx->vtun_gate_encryption == 4 && ctx->wpad_no_full)
		ctx->vtun_gate_encryption = 0;
	if (ctx->vtun_gate_encryption >= 0 && ctx->vtun_gate_encryption <= 4)
		mesh_log_info(ctx, "option vtun_gate_encryption [ %d ]", ctx->vtun_gate_encryption);
	else
		mesh_log_err(ctx, "option vtun_gate_encryption must be 0 (none/owe_transition), 1 (sae, aka wpa3), 2 (sae-mixed, aka wpa2/wpa3), 3 (psk2, aka wpa2) or 4 (owe)");

	if (mesh_uci_get("mesh11sd.setup.vtun_gate_key", buf, sizeof(buf)) == 0)
		snprintf(ctx->vtun_gate_key, sizeof(ctx->vtun_gate_key), "%s", buf);
	else
		ctx->vtun_gate_key[0] = '\0';
	if (ctx->vtun_gate_encryption == 4)
		snprintf(ctx->vtun_gate_key, sizeof(ctx->vtun_gate_key), "owe_null_key");
	if (ctx->vtun_gate_key[0] && strlen(ctx->vtun_gate_key) < 8 &&
	    ctx->vtun_gate_encryption != 4) {
		mesh_log_err(ctx, "vtun_gate_key is too short, it must be 8 or more characters");
		ctx->vtun_gate_key[0] = '\0';
	}
	mesh_log_info(ctx, "option vtun_gate_key [ %s ]",
		      ctx->vtun_gate_key[0] ? "set" : "unset");

	if (mesh_uci_get("mesh11sd.setup.mesh_gate_enable", buf, sizeof(buf)) == 0)
		ctx->mesh_gate_enable = parse_int_default(buf, 1);
	else
		ctx->mesh_gate_enable = 1;

	/* Peers only: 1 sets mesh_fwding 0, so this node does not forward
	 * for other nodes (mesh_apply_mesh_params). Ignored on a portal. */
	if (mesh_uci_get("mesh11sd.setup.disable_hwmp_forwarding", buf, sizeof(buf)) == 0)
		ctx->disable_hwmp_forwarding = parse_int_default(buf, 0) > 0 ? 1 : 0;
	else
		ctx->disable_hwmp_forwarding = 0;
	mesh_log_info(ctx, "option disable_hwmp_forwarding [ %d ]", ctx->disable_hwmp_forwarding);
	if (mesh_uci_get("mesh11sd.setup.mesh_leechmode_enable", buf, sizeof(buf)) == 0 ||
	    mesh_uci_get("mesh11sd.setup.mesh_gate_only", buf, sizeof(buf)) == 0)
		mesh_log_warn(ctx, "option mesh_leechmode_enable is no longer supported, see disable_hwmp_forwarding");

	if (mesh_uci_get("mesh11sd.setup.txpower", buf, sizeof(buf)) == 0)
		snprintf(ctx->txpower, sizeof(ctx->txpower), "%s", buf);
	else
		ctx->txpower[0] = '\0';

	if (mesh_uci_get("mesh11sd.setup.mesh_dtim_period", buf, sizeof(buf)) == 0)
		ctx->mesh_dtim_period = parse_int_default(buf, 2);
	else
		ctx->mesh_dtim_period = 2;

	if (mesh_uci_get("mesh11sd.setup.mesh_node_mobility_level", buf, sizeof(buf)) == 0)
		ctx->mesh_node_mobility_level = parse_int_default(buf, 2);
	else
		ctx->mesh_node_mobility_level = 2;

	if (mesh_uci_get("mesh11sd.setup.use_default_beacon_interval", buf, sizeof(buf)) == 0)
		ctx->use_default_beacon_interval = parse_int_default(buf, 1) > 0 ? 1 : 0;
	else
		ctx->use_default_beacon_interval = 1;

	/* beacon from mobility level 2 default unless overridden later */
	{
		static const int beacons[] = { 100, 50, 25, 20, 15, 15, 15 };
		int lvl = ctx->mesh_node_mobility_level;
		if (lvl < 0 || lvl > 6)
			lvl = 2;
		ctx->mesh_beacon_interval = ctx->use_default_beacon_interval ? 100 : beacons[lvl];
	}

	if (mesh_uci_get("mesh11sd.setup.odhcpd_log_level", buf, sizeof(buf)) == 0)
		ctx->odhcpd_log_level = parse_int_default(buf, 3);
	else
		ctx->odhcpd_log_level = 3;

	/* v7: 0-2 quiet, 3 info, 4 debug, 5 excessive (default 2) */
	if (mesh_uci_get("mesh11sd.setup.wpad_debuglevel", buf, sizeof(buf)) == 0 && buf[0])
		ctx->wpad_debuglevel = parse_int_default(buf, 2);
	else
		ctx->wpad_debuglevel = 2;
	mesh_log_info(ctx, "option wpad_debuglevel [ %d ]", ctx->wpad_debuglevel);

	if (mesh_uci_get("mesh11sd.setup.reboot_on_error", buf, sizeof(buf)) == 0)
		ctx->reboot_on_error = parse_int_default(buf, 0) ? 1 : 0;
	else
		ctx->reboot_on_error = 0;
	if (mesh_uci_get("mesh11sd.setup.reboot_on_wedge", buf, sizeof(buf)) == 0)
		ctx->reboot_on_wedge = parse_int_default(buf, 1) ? 1 : 0;
	else
		ctx->reboot_on_wedge = 1;
	mesh_log_info(ctx, "option reboot_on_wedge [ %d ]", ctx->reboot_on_wedge);
	if (mesh_uci_get("mesh11sd.setup.stop_on_error", buf, sizeof(buf)) == 0)
		ctx->stop_on_error = parse_int_default(buf, 0) ? 1 : 0;
	else
		ctx->stop_on_error = 0;
	if (mesh_uci_get("mesh11sd.setup.swconfig_mac_skip", buf, sizeof(buf)) == 0)
		ctx->swconfig_mac_skip = !strcmp(buf, "1") ? 1 : 0;
	else
		ctx->swconfig_mac_skip = 0;

	if (mesh_uci_get("mesh11sd.setup.mesh_backhaul_led", buf, sizeof(buf)) == 0 && buf[0])
		snprintf(ctx->mesh_backhaul_led, sizeof(ctx->mesh_backhaul_led), "%s", buf);
	else
		snprintf(ctx->mesh_backhaul_led, sizeof(ctx->mesh_backhaul_led), "auto");
	if (mesh_uci_get("mesh11sd.setup.mesh_mac_forced_forwarding", buf, sizeof(buf)) == 0)
		ctx->mesh_mac_forced_forwarding = parse_int_default(buf, 1);
	else
		ctx->mesh_mac_forced_forwarding = 1;
	if (mesh_uci_get("mesh11sd.setup.gateway_proxy_arp", buf, sizeof(buf)) == 0)
		ctx->gateway_proxy_arp = parse_int_default(buf, 1);
	else
		ctx->gateway_proxy_arp = 1;
	if (mesh_uci_get("mesh11sd.setup.watchdog_nonvolatile_log", buf, sizeof(buf)) == 0)
		ctx->watchdog_nonvolatile_log = parse_int_default(buf, 0);
	else
		ctx->watchdog_nonvolatile_log = 0;
	if (mesh_uci_get("mesh11sd.setup.mesh_path_stabilisation", buf, sizeof(buf)) == 0 ||
	    mesh_uci_get("mesh11sd.setup.reactive_path_stabilisation_threshold", buf, sizeof(buf)) == 0)
		mesh_log_warn(ctx, "option mesh_path_stabilisation is no longer supported, see mesh_node_mobility_level");
	/* v7 get_current_setup vtun_ip: if unset, generate_ipv4_base(auto_mesh_key) */
	{
		char vtun_net[64] = "";
		char generated[32];
		char lan_ip[64] = "", lan_mask[64] = "", lankey[64];
		const char *lannet = ctx->portal_detect == 3 ? "lan" :
			(ctx->auto_mesh_network[0] ? ctx->auto_mesh_network : "lan");
		int have_setup = (mesh_uci_get("mesh11sd.setup.vtun_ip", buf, sizeof(buf)) == 0 &&
				  buf[0]);
		mesh_uci_get("network.vtunlan.ipaddr", vtun_net, sizeof(vtun_net));
		if (have_setup)
			snprintf(ctx->vtun_ip, sizeof(ctx->vtun_ip), "%s", buf);
		else if (vtun_net[0])
			snprintf(ctx->vtun_ip, sizeof(ctx->vtun_ip), "%s", vtun_net);
		else if (ctx->auto_mesh_key[0]) {
			/* auto vtun_ip: keep clear of the lan subnet too */
			snprintf(lankey, sizeof(lankey), "network.%s.ipaddr", lannet);
			mesh_uci_get(lankey, lan_ip, sizeof(lan_ip));
			snprintf(lankey, sizeof(lankey), "network.%s.netmask", lannet);
			mesh_uci_get(lankey, lan_mask, sizeof(lan_mask));
			if (mesh_generate_ipv4_base(ctx, ctx->auto_mesh_key, generated,
						    sizeof(generated), NULL, lan_ip,
						    lan_mask) == 0)
				snprintf(ctx->vtun_ip, sizeof(ctx->vtun_ip), "%s", generated);
			else
				snprintf(ctx->vtun_ip, sizeof(ctx->vtun_ip), "auto");
		}
		else
			snprintf(ctx->vtun_ip, sizeof(ctx->vtun_ip), "auto");
	}
	/* v7: invalid masks are replaced with 255.255.255.0. A CIDR prefix
	 * (24 or /24) is accepted too. */
	snprintf(ctx->vtun_mask, sizeof(ctx->vtun_mask), "255.255.255.0");
	if (mesh_uci_get("mesh11sd.setup.vtun_mask", buf, sizeof(buf)) == 0 && buf[0] &&
	    ipv4_mask_normalise(buf, ctx->vtun_mask, sizeof(ctx->vtun_mask)) != 0) {
		mesh_log_warn(ctx, "option vtun_mask [ %s ] is not a valid netmask, using [ 255.255.255.0 ]", buf);
		snprintf(ctx->vtun_mask, sizeof(ctx->vtun_mask), "255.255.255.0");
	}
	mesh_log_info(ctx, "option vtun_mask [ %s ]", ctx->vtun_mask);
	if (mesh_uci_get("mesh11sd.setup.vtun_path_cost", buf, sizeof(buf)) == 0)
		ctx->vtun_path_cost = parse_int_default(buf, 65525);
	else
		ctx->vtun_path_cost = 65525;
	if (mesh_uci_get("mesh11sd.setup.vtun_isolate", buf, sizeof(buf)) == 0)
		ctx->vtun_isolate = parse_int_default(buf, 0);
	else
		ctx->vtun_isolate = 0;
	if (mesh_uci_get("mesh11sd.setup.move_ethernet_to_vxlan_bridge", buf, sizeof(buf)) == 0)
		ctx->move_ethernet_to_vxlan_bridge = parse_int_default(buf, 0);
	else
		ctx->move_ethernet_to_vxlan_bridge = 0;

	/* v7: empty or >1 falls back to 1; 0 is kept */
	ctx->connect_show_all = 1;
	if (mesh_uci_get("mesh11sd.setup.connect_show_all", buf, sizeof(buf)) == 0 &&
	    buf[0]) {
		int v = parse_int_default(buf, 1);

		if (v > 1)
			v = 1;
		ctx->connect_show_all = v;
	}
	mesh_log_info(ctx, "option connect_show_all [ %d ]", ctx->connect_show_all);
	/* CPE IPv6: nat66 (default) or pd (prefix delegation). v7 relay mode
	 * is not supported: Android drops IPv6 behind an RA/NDP relay. */
	if (mesh_uci_get("mesh11sd.setup.cpe_mode", buf, sizeof(buf)) != 0 || !buf[0])
		snprintf(buf, sizeof(buf), "nat66");
	if (!strcmp(buf, "prefix_delegation"))
		snprintf(buf, sizeof(buf), "pd");
	if (strcmp(buf, "nat66") != 0 && strcmp(buf, "pd") != 0) {
		if (ctx->portal_detect == 3)
			mesh_log_warn(ctx, "option cpe_mode [ %s ] is not supported, using nat66", buf);
		snprintf(buf, sizeof(buf), "nat66");
	}
	snprintf(ctx->cpe_mode, sizeof(ctx->cpe_mode), "%s", buf);
	if (ctx->portal_detect == 3)
		mesh_log_info(ctx, "option cpe_mode [ %s ]", ctx->cpe_mode);
	/* v7: start opennds on a portal or CPE, stop it on a peer */
	if (mesh_uci_get("mesh11sd.setup.manage_opennds_startup", buf, sizeof(buf)) == 0 && buf[0])
		ctx->manage_opennds_startup = parse_int_default(buf, 1) ? 1 : 0;
	else
		ctx->manage_opennds_startup = 1;
	mesh_log_info(ctx, "option manage_opennds_startup [ %d ]", ctx->manage_opennds_startup);
	if (!ctx->mesh_backhaul_led[0])
		snprintf(ctx->mesh_backhaul_led, sizeof(ctx->mesh_backhaul_led), "auto");
	ctx->mesh_driver[0] = '\0';

	(void)saved_mute;
	return 0;
}

/*
 * mesh11sd config_reload: read the setup section again while the daemon
 * runs, without a restart and without touching staged UCI changes.
 *
 * The setup is read into a copy of the context, and only the options the
 * main loop uses on every pass are taken from it:
 *
 *   debuglevel, enabled, log_mountpoint, max_log_entries, checkinterval,
 *   loop_interval_delta, channel_tracking_checkinterval,
 *   portal_detect_threshold, interface_timeout, mesh_path_cost,
 *   mesh_metric_threshold, mesh_node_mobility_level (run time settings),
 *   disable_hwmp_forwarding, mesh_mac_forced_forwarding, gateway_proxy_arp,
 *   reboot_on_error, reboot_on_wedge, stop_on_error, manage_opennds_startup, txpower.
 *
 * A changed txpower is applied with iw straight away, as mesh11sd txpower
 * does (mesh_apply_txpower), without writing UCI.
 *
 * watchdog_nonvolatile_log is already re-read every third loop.
 *
 * Everything else is left as it is. Options used to build the wireless
 * and network configuration (country, auto_mesh_id, auto_mesh_key,
 * auto_mesh_band, channel_bandwidth_2g, portal_channel, mesh_phy_index,
 * auto_mesh_network, mesh_basename, ssid_suffix_enable, keep_system_ssids,
 * mesh_gate_base_ssid, the gate and vtun encryption and keys, tun_id and
 * the other vtun options, portal_use_default_ipv4, mesh_dtim_period,
 * use_default_beacon_interval) only take effect when that configuration
 * is built: at first configuration (no mesh interface yet), or, with
 * auto_config 1, when a committed change to the
 * mesh11sd config rebuilds the portal configuration (managed.c).
 * auto_config, portal_detect, commit_all, wpad_debuglevel, odhcpd_log_level,
 * mesh_backhaul_led and the mesh_params section need a restart.
 */
void mesh_ctx_reload_setup(struct mesh_ctx *ctx)
{
	static struct mesh_ctx fresh;	/* large; keep it off the stack */

	fresh = *ctx;
	mesh_ctx_load_setup(&fresh);
	/* keep the log numbering and repeat check from the copy's messages */
	ctx->entrynum = fresh.entrynum;
	snprintf(ctx->last_syslogmessage, sizeof(ctx->last_syslogmessage), "%s",
		 fresh.last_syslogmessage);

	ctx->debuglevel = fresh.debuglevel;
	ctx->enabled = fresh.enabled;
	snprintf(ctx->log_mountpoint, sizeof(ctx->log_mountpoint), "%s",
		 fresh.log_mountpoint);
	snprintf(ctx->log_mountpoint_wanted, sizeof(ctx->log_mountpoint_wanted), "%s",
		 fresh.log_mountpoint_wanted);
	ctx->max_log_entries = fresh.max_log_entries;
	ctx->checkinterval = fresh.checkinterval;
	ctx->loop_interval_delta = fresh.loop_interval_delta;
	ctx->channel_tracking_checkinterval = fresh.channel_tracking_checkinterval;
	ctx->interface_timeout = fresh.interface_timeout;
	ctx->mesh_path_cost = fresh.mesh_path_cost;
	ctx->mesh_metric_threshold = fresh.mesh_metric_threshold;
	ctx->mesh_node_mobility_level = fresh.mesh_node_mobility_level;
	ctx->disable_hwmp_forwarding = fresh.disable_hwmp_forwarding;
	ctx->mesh_mac_forced_forwarding = fresh.mesh_mac_forced_forwarding;
	ctx->gateway_proxy_arp = fresh.gateway_proxy_arp;
	ctx->reboot_on_error = fresh.reboot_on_error;
	ctx->reboot_on_wedge = fresh.reboot_on_wedge;
	ctx->stop_on_error = fresh.stop_on_error;
	ctx->manage_opennds_startup = fresh.manage_opennds_startup;
	if (fresh.txpower[0] && strcmp(fresh.txpower, ctx->txpower) != 0) {
		int dbm = atoi(fresh.txpower);

		snprintf(ctx->txpower, sizeof(ctx->txpower), "%s", fresh.txpower);
		if (strspn(fresh.txpower, "0123456789") != strlen(fresh.txpower) || dbm < 1)
			mesh_log_warn(ctx, "option txpower [ %s ] is not a whole number of dBm, not applied",
				      fresh.txpower);
		else if (mesh_apply_txpower(ctx, dbm) < 0)
			mesh_log_notice(ctx, "option txpower [ %d ] dBm: no mesh interface is up, not applied", dbm);
		else
			mesh_log_notice(ctx, "option txpower [ %d ] dBm applied", dbm);
	}
	/* derived from portal_detect, which is kept: 0 means no threshold */
	if (ctx->portal_detect == fresh.portal_detect)
		ctx->portal_detect_threshold = fresh.portal_detect_threshold;

	if (fresh.auto_config != ctx->auto_config)
		mesh_log_notice(ctx, "option auto_config changed to [ %d ] - reboot to apply",
				fresh.auto_config);
	if (fresh.portal_detect != ctx->portal_detect)
		mesh_log_notice(ctx, "option portal_detect changed to [ %d ] - reboot to apply",
				fresh.portal_detect);
	if (fresh.commit_all != ctx->commit_all)
		mesh_log_notice(ctx, "option commit_all changed to [ %d ] - reboot to apply",
				fresh.commit_all);
	if (fresh.wpad_debuglevel != ctx->wpad_debuglevel)
		mesh_log_notice(ctx, "option wpad_debuglevel changed to [ %d ] - reboot to apply",
				fresh.wpad_debuglevel);
}

/* mesh11sd config_reload: leave the request for the daemon's next loop. */
int mesh_request_config_reload(void)
{
	mesh_mkdir_p(MESH11SD_TMPDIR);
	return mesh_file_write(MESH11SD_RELOAD_FLAG, "1\n");
}

/*
 * The auto_config confidence test: the daemon applies the auto
 * configuration without committing it while the test flag exists, so a
 * reboot reverts it. It can only be started while auto_config is 0 and no
 * test is running. With auto_config on, a leftover flag is removed.
 */
int mesh_auto_config_test_check(struct mesh_ctx *ctx)
{
	char running[16];

	if (ctx->auto_config != 0) {
		unlink(MESH11SD_AUTO_CONFIG_TEST_FLAG);
		return MESH_AUTO_CONFIG_TEST_ON;
	}
	/* auto_config only changes on a restart: a daemon still running
	 * with it on must not see the test flag */
	if (mesh_running_setup_get("auto_config", running, sizeof(running)) == 0 &&
	    strcmp(running, "0") != 0)
		return MESH_AUTO_CONFIG_TEST_RESTART;
	if (mesh_auto_config_test_running())
		return MESH_AUTO_CONFIG_TEST_RUNNING;
	return MESH_AUTO_CONFIG_TEST_OK;
}

int mesh_auto_config_test_running(void)
{
	return access(MESH11SD_AUTO_CONFIG_TEST_FLAG, F_OK) == 0;
}

int mesh_auto_config_test_start(void)
{
	mesh_mkdir_p(MESH11SD_TMPDIR);
	return mesh_file_write(MESH11SD_AUTO_CONFIG_TEST_FLAG, "");
}

/*
 * The options that config_reload does not apply, as "name=value" lines.
 * The daemon writes its own values to MESH11SD_RUNNING_SETUP at startup,
 * so status can tell when the saved configuration needs a restart.
 */
static void restart_options_format(struct mesh_ctx *ctx, char *out, size_t outlen)
{
	snprintf(out, outlen,
		 "auto_config=%d\n"
		 "portal_detect=%d\n"
		 "commit_all=%d\n"
		 "wpad_debuglevel=%d\n"
		 "odhcpd_log_level=%d\n"
		 "mesh_backhaul_led=%s\n"
		 "mesh_multi_interfaces=%d\n"
		 "swconfig_mac_skip=%d\n"
		 "cpe_mode=%s\n"
		 "move_ethernet_to_vxlan_bridge=%d\n",
		 ctx->auto_config, ctx->portal_detect, ctx->commit_all,
		 ctx->wpad_debuglevel, ctx->odhcpd_log_level, ctx->mesh_backhaul_led,
		 ctx->mesh_multi_interfaces_enabled, ctx->swconfig_mac_skip,
		 ctx->cpe_mode, ctx->move_ethernet_to_vxlan_bridge);
}

int mesh_write_running_setup(struct mesh_ctx *ctx)
{
	char buf[512];

	restart_options_format(ctx, buf, sizeof(buf));
	mesh_mkdir_p(MESH11SD_TMPDIR);
	return mesh_file_write(MESH11SD_RUNNING_SETUP, buf);
}

/* One "name=value" from text; 0 if found. */
static int option_from_lines(const char *text, const char *name, char *out, size_t outlen)
{
	size_t n = strlen(name);
	const char *p = text;

	while (p && *p) {
		if (!strncmp(p, name, n) && p[n] == '=') {
			const char *v = p + n + 1;
			size_t len = strcspn(v, "\n");

			if (len >= outlen)
				len = outlen - 1;
			memcpy(out, v, len);
			out[len] = '\0';
			return 0;
		}
		p = strchr(p, '\n');
		if (p)
			p++;
	}
	return 1;
}

/* The running daemon's value of a restart option; 0 if known. */
int mesh_running_setup_get(const char *name, char *out, size_t outlen)
{
	char buf[512];
	size_t n;
	FILE *f = fopen(MESH11SD_RUNNING_SETUP, "r");

	if (!f)
		return 1;
	n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	buf[n] = '\0';
	return option_from_lines(buf, name, out, outlen);
}

/*
 * Compare the restart options of ctx (the saved configuration) with the
 * running daemon's. names gets the changed ones, separated by spaces.
 * Returns how many differ, or -1 if the running values are not known.
 */
int mesh_restart_options_changed(struct mesh_ctx *ctx, char *names, size_t namelen)
{
	char saved[512], *line, *p;
	int changed = 0;

	names[0] = '\0';
	if (access(MESH11SD_RUNNING_SETUP, R_OK) != 0)
		return -1;
	restart_options_format(ctx, saved, sizeof(saved));
	p = saved;
	while ((line = strsep(&p, "\n")) != NULL) {
		char *eq = strchr(line, '=');
		char running[96];

		if (!eq)
			continue;
		*eq = '\0';
		if (mesh_running_setup_get(line, running, sizeof(running)) == 0 &&
		    !strcmp(running, eq + 1))
			continue;
		snprintf(names + strlen(names), namelen - strlen(names), "%s%s",
			 changed ? " " : "", line);
		changed++;
	}
	return changed;
}

/* Defaults that changed since v7. A v7 user who never set these would
 * get the new behaviour silently, so say so once at startup. */
static int setup_unset(const char *opt)
{
	char key[96], buf[64];

	snprintf(key, sizeof(key), "mesh11sd.setup.%s", opt);
	return mesh_uci_get(key, buf, sizeof(buf)) != 0 || !buf[0];
}

void mesh_warn_v7_defaults(struct mesh_ctx *ctx)
{
	char buf[16];

	if (setup_unset("mesh_node_mobility_level"))
		mesh_log_warn(ctx, "option mesh_node_mobility_level not set, using [ 2 ] (v7 default was 1)");
	if (setup_unset("use_default_beacon_interval"))
		mesh_log_warn(ctx, "option use_default_beacon_interval not set, using [ 1 ] (v7 default was 0)");
	if (setup_unset("gateway_proxy_arp"))
		mesh_log_warn(ctx, "option gateway_proxy_arp not set, using [ 1 ] (v7 default was 0)");
	/* v7 2g kept the radio's htmode (usually 20 MHz); only 2g40 meant 40 */
	if (mesh_uci_get("mesh11sd.setup.auto_mesh_band", buf, sizeof(buf)) == 0 &&
	    !strcmp(buf, "2g") && setup_unset("channel_bandwidth_2g"))
		mesh_log_warn(ctx, "option auto_mesh_band [ 2g ] now uses 40 MHz (v7 used the radio setting), set channel_bandwidth_2g 20 for 20 MHz");
}

int mesh_check_config_params(struct mesh_ctx *ctx)
{
	char buf[64];
	int mesh_fwding = 1;
	int mesh_retry = 255, mesh_confirm = 255, mesh_holding = 255;
	int gate_ann = 1;

	if (mesh_param_get("mesh_fwding", buf, sizeof(buf)) == 0)
		mesh_fwding = parse_int_default(buf, 1);
	mesh_param_set("mesh_fwding", mesh_fwding ? "1" : "0");

	if (mesh_param_get("mesh_retry_timeout", buf, sizeof(buf)) == 0)
		mesh_retry = parse_int_default(buf, 255);
	snprintf(buf, sizeof(buf), "%d", mesh_retry);
	mesh_param_set("mesh_retry_timeout", buf);

	if (mesh_param_get("mesh_confirm_timeout", buf, sizeof(buf)) == 0)
		mesh_confirm = parse_int_default(buf, 255);
	snprintf(buf, sizeof(buf), "%d", mesh_confirm);
	mesh_param_set("mesh_confirm_timeout", buf);

	if (mesh_param_get("mesh_holding_timeout", buf, sizeof(buf)) == 0)
		mesh_holding = parse_int_default(buf, 255);
	snprintf(buf, sizeof(buf), "%d", mesh_holding);
	mesh_param_set("mesh_holding_timeout", buf);

	if (mesh_param_get("mesh_rssi_threshold", buf, sizeof(buf)) == 0)
		ctx->mesh_rssi_threshold = parse_int_default(buf, -63);
	else
		ctx->mesh_rssi_threshold = -63;
	if (ctx->mesh_rssi_threshold > 0)
		ctx->mesh_rssi_threshold = -63;
	snprintf(buf, sizeof(buf), "%d", ctx->mesh_rssi_threshold);
	mesh_param_set("mesh_rssi_threshold", buf);
	mesh_log_info(ctx, "option mesh_rssi_threshold [ %d ]", ctx->mesh_rssi_threshold);

	if (mesh_param_get("mesh_gate_announcements", buf, sizeof(buf)) == 0)
		gate_ann = parse_int_default(buf, 1);
	if (gate_ann == 1 && ctx->mesh_gate_enable == 0)
		gate_ann = 0;
	mesh_param_set("mesh_gate_announcements", gate_ann ? "1" : "0");

	/* v7 writes these only if unset. Mobility may later overwrite
	 * rootmode, max_peer_links and rssi. Portals force rootmode 4. */
	mesh_param_default(ctx, "mesh_hwmp_rootmode", "0");
	mesh_param_default(ctx, "mesh_hwmp_root_interval", "5000");
	mesh_param_default(ctx, "mesh_hwmp_active_path_to_root_timeout", "6000");
	mesh_param_default(ctx, "mesh_max_peer_links", "16");
	mesh_param_default(ctx, "mesh_plink_timeout", "500");

	return 0;
}
