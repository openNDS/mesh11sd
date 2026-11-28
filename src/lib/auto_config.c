/* SPDX-License-Identifier: GPL-2.0-or-later
 * Chunk 4: v7 auto_config, backups, mesh_gate_state, restart_mesh.
 */
#include "mesh11sd.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int phy_index_hex(const char *phy)
{
	int n = 0;
	const char *p = phy;

	if (!p)
		return 0;
	if (!strncmp(p, "phy", 3))
		p += 3;
	n = atoi(p);
	return n;
}

static void radio_index_str(const char *radio, char *out, size_t outlen)
{
	const char *p = radio;
	int n;

	if (!strncmp(p, "radio", 5))
		p += 5;
	n = atoi(p);
	snprintf(out, outlen, "%x", n);
}


/* From "wireless.<section>.mode='ap'" return section name. */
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


static const char *backup_configs[] = {
	"mesh11sd", "wireless", "dhcp", "network", "firewall", "system", NULL
};

/*
 * Keep a copy of each config as it was before mesh11sd first ran.
 * Called on every daemon start; an existing backup is never replaced,
 * so revert_all always restores the original state.
 */
int mesh_backup_configs(struct mesh_ctx *ctx)
{
	int i;

	for (i = 0; backup_configs[i]; i++) {
		char src[64], dst[96];

		snprintf(src, sizeof(src), "/etc/config/%s", backup_configs[i]);
		snprintf(dst, sizeof(dst), "/etc/config/%s_mesh11sd_default",
			 backup_configs[i]);
		if (access(dst, F_OK) != 0 && access(src, R_OK) == 0) {
			char *argv[] = { "cp", src, dst, NULL };

			mesh_run_capture(argv, NULL, 0);
			mesh_log_info(ctx, "Saved %s as backup for revert_all", dst);
		}
	}
	return 0;
}

int mesh_backup_defaults(struct mesh_ctx *ctx)
{
	int i;

	mesh_log_info(ctx, "Initialising state for auto_config");
	for (i = 0; backup_configs[i]; i++)
		mesh_uci_revert(backup_configs[i]);
	return mesh_backup_configs(ctx);
}

int mesh_mesh_gate_state(struct mesh_ctx *ctx)
{
	char show[8192];
	char *p, *line;
	char mesh_device[64] = "";
	int ifdisable = (ctx->mesh_gate_enable == 1 || ctx->mesh_gate_enable == 2) ? 0 : 1;

	(void)ifdisable;
	if (ctx->active_mesh_ifname[0]) {
		char filter[128];
		snprintf(filter, sizeof(filter), "%s", ctx->active_mesh_ifname);
		if (mesh_uci_show_filter("wireless", filter, show, sizeof(show)) == 0) {
			p = show;
			while ((line = strsep(&p, " \n")) != NULL) {
				char key[96], val[64];
				char sect[96];
				char *eq = strchr(line, '=');
				if (!eq)
					continue;
				snprintf(sect, sizeof(sect), "%s", line);
				sect[eq - line] = '\0';
				snprintf(key, sizeof(key), "%s.device", sect);
				if (mesh_uci_get(key, val, sizeof(val)) == 0)
					snprintf(mesh_device, sizeof(mesh_device), "%s", val);
				break;
			}
		}
	}

	{
		char *uargv[] = { "uci", "show", "wireless", NULL };
		char raw[16384];
		if (mesh_run_capture(uargv, raw, sizeof(raw)) != 0)
			return 0;
		p = raw;
		while ((line = strsep(&p, "\n")) != NULL) {
			char sect[96], key[128], gate_device[64], setl[160];
			if (!strstr(line, ".mode='ap'") && !strstr(line, ".mode=ap"))
				continue;
			if (wifi_section_from_mode_line(line, sect, sizeof(sect)) != 0)
				continue;
			snprintf(key, sizeof(key), "wireless.%s.device", sect);
			if (mesh_uci_get(key, gate_device, sizeof(gate_device)) != 0)
				continue;
			if (ctx->mesh_gate_enable == 1)
				snprintf(setl, sizeof(setl), "set wireless.%s.disabled='0'", sect);
			else if (ctx->mesh_gate_enable == 0)
				snprintf(setl, sizeof(setl), "set wireless.%s.disabled='1'", sect);
			else if (ctx->mesh_gate_enable == 2 && mesh_device[0] &&
				 !strcmp(gate_device, mesh_device))
				snprintf(setl, sizeof(setl), "set wireless.%s.disabled='1'", sect);
			else
				snprintf(setl, sizeof(setl), "set wireless.%s.disabled='0'", sect);
			mesh_uci_batch_line(setl);
		}
	}
	/* v7: separate vxradio pass — disable vxradio on the mesh radio when
	 * mesh_gate_enable=2 (gates only on non-mesh radios). */
	if (ctx->mesh_gate_enable == 2 && mesh_device[0]) {
		char *uargv[] = { "uci", "show", "wireless", NULL };
		char raw[16384];
		if (mesh_run_capture(uargv, raw, sizeof(raw)) == 0) {
			p = raw;
			while ((line = strsep(&p, "\n")) != NULL) {
				char sect[96], key[128], gate_device[64], setl[160];
				if (!strstr(line, "vtunlan"))
					continue;
				/* wireless.vxradioN.network='vtunlan' */
				if (!strstr(line, ".network="))
					continue;
				{
					char *dot = strchr(line, '.');
					char *dot2;
					if (!dot)
						continue;
					dot2 = strchr(dot + 1, '.');
					if (!dot2)
						continue;
					snprintf(sect, sizeof(sect), "%.*s",
						 (int)(dot2 - (dot + 1)), dot + 1);
				}
				if (strncmp(sect, "vxradio", 7) != 0)
					continue;
				snprintf(key, sizeof(key), "wireless.%s.device", sect);
				if (mesh_uci_get(key, gate_device, sizeof(gate_device)) != 0)
					continue;
				if (!strcmp(gate_device, mesh_device)) {
					snprintf(setl, sizeof(setl),
						 "set wireless.%s.disabled='1'", sect);
					mesh_uci_batch_line(setl);
				}
			}
		}
	}
	return 0;
}



/* v7 check_mesh_params: `iw ... get mesh_param $param | awk '{print $1}'`
 * so "1500 TUs", "100 milliseconds", "-72 dBm" compare equal to "1500"/"100"/"-72". */
static int mesh_param_values_equal(const char *live, const char *conf)
{
	char live_tok[64], conf_tok[64];
	const char *s;
	size_t n;
	char *e1, *e2;
	long a, b;

	if (!live || !conf)
		return 0;
	while (*live == ' ' || *live == '\t')
		live++;
	s = live;
	while (*s && *s != ' ' && *s != '\t')
		s++;
	n = (size_t)(s - live);
	if (n == 0 || n >= sizeof(live_tok))
		return 0;
	memcpy(live_tok, live, n);
	live_tok[n] = '\0';

	while (*conf == ' ' || *conf == '\t')
		conf++;
	s = conf;
	while (*s && *s != ' ' && *s != '\t')
		s++;
	n = (size_t)(s - conf);
	if (n == 0 || n >= sizeof(conf_tok))
		return 0;
	memcpy(conf_tok, conf, n);
	conf_tok[n] = '\0';

	if (!strcmp(live_tok, conf_tok))
		return 1;
	a = strtol(live_tok, &e1, 10);
	b = strtol(conf_tok, &e2, 10);
	if (e1 != live_tok && e2 != conf_tok && *e1 == '\0' && *e2 == '\0' && a == b)
		return 1;
	return 0;
}

int mesh_apply_mesh_params(struct mesh_ctx *ctx)
{
	/* v7 check_mesh_params: for every live mesh_param from iw dump, if
	 * the effective value (stash or mesh11sd.mesh_params) differs, iw set it. */
	char dump[8192];
	int no_fwding = 0;

	/* disable_hwmp_forwarding: peers only. A portal must forward. */
	if (ctx->disable_hwmp_forwarding) {
		static int logged_portal = -1;
		int portal = !strcmp(ctx->detected_state, "portal") ||
			     ctx->portal_detect == 0 || ctx->portal_detect == 4;

		if (portal != logged_portal) {
			if (portal)
				mesh_log_notice(ctx, "option disable_hwmp_forwarding is ignored on a portal");
			else
				mesh_log_notice(ctx, "option disable_hwmp_forwarding: this peer does not forward for other nodes");
			logged_portal = portal;
		}
		no_fwding = !portal;
	}

	mesh_get_mesh_iflist(ctx);
	for (int i = 0; i < ctx->iflist_count; i++) {
		char *p, *line;
		const char *iface = ctx->iflist[i];

		if (mesh_get_mesh_params_dump(iface, dump, sizeof(dump)) != 0)
			continue;
		p = dump;
		while ((line = strsep(&p, "\n")) != NULL) {
			char name[64], live[64], conf[64];
			char *eq;

			if (!line[0])
				continue;
			eq = strstr(line, " = ");
			if (!eq)
				continue;
			{
				size_t n = (size_t)(eq - line);
				if (n >= sizeof(name))
					n = sizeof(name) - 1;
				memcpy(name, line, n);
				name[n] = '\0';
			}
			snprintf(live, sizeof(live), "%s", eq + 3);
			{
				char *nl = strchr(live, '\n');
				if (nl)
					*nl = '\0';
			}
			if (no_fwding && !strcmp(name, "mesh_fwding"))
				snprintf(conf, sizeof(conf), "0");
			else if (mesh_param_get(name, conf, sizeof(conf)) != 0)
				continue;
			if (mesh_param_values_equal(live, conf))
				continue;
			/* v7 check_mesh_params: rssi is applied only if the
			 * $tmpdir/mesh_rssi_threshold lock is absent; then write
			 * meshinterface and call all_nodes_rssi_update (may wifi).
			 * The lock is created by the CLI (no force), not here. */
			if (!strcmp(name, "mesh_rssi_threshold")) {
				char content[96];
				char *argv[] = {
					"iw", "dev", (char *)iface, "set", "mesh_param",
					name, conf, NULL
				};
				char iwstatus[256] = "";

				if (access(MESH11SD_TMPDIR "/mesh_rssi_threshold",
					   F_OK) == 0)
					continue;
				mesh_log_info(ctx,
					      "Old value:%s=%s, Setting new value:%s=%s",
					      name, live, name, conf);
				mesh_run_capture(argv, iwstatus, sizeof(iwstatus));
				if (iwstatus[0])
					mesh_log_err(ctx, "%s: %s", name, iwstatus);
				ctx->mesh_rssi_threshold = atoi(conf);
				snprintf(content, sizeof(content),
					 "meshinterface=\"%s\"\n", iface);
				mesh_file_write(MESH11SD_TMPDIR "/meshinterface",
						content);
				mesh_all_nodes_rssi_update(ctx);
				continue;
			}
			mesh_log_info(ctx,
				      "Old value:%s=%s, Setting new value:%s=%s",
				      name, live, name, conf);
			{
				char *argv[] = {
					"iw", "dev", (char *)iface, "set", "mesh_param",
					name, conf, NULL
				};
				char iwstatus[256] = "";
				mesh_run_capture(argv, iwstatus, sizeof(iwstatus));
				if (iwstatus[0])
					mesh_log_err(ctx, "%s: %s", name, iwstatus);
			}
		}
	}
	return 0;
}

int mesh_all_nodes_rssi_update(struct mesh_ctx *ctx)
{
	int ri;

	/* v7 all_nodes_rssi_update: restart_mesh only if auto_config > 0,
	 * $tmpdir/meshinterface exists, and $tmpdir/mesh_rssi_threshold does not. */
	if (ctx->auto_config <= 0)
		return 0;
	if (access(MESH11SD_TMPDIR "/meshinterface", F_OK) != 0)
		return 0;
	if (access(MESH11SD_TMPDIR "/mesh_rssi_threshold", F_OK) == 0)
		return 0;

	mesh_log_debug(ctx, "Disconnecting nodes");
	unlink(MESH11SD_TMPDIR "/meshinterface");
	mesh_get_wiphys(ctx);
	for (ri = 0; ri < ctx->radio_count; ri++) {
		char radiohex[8], setl[160];

		radio_index_str(ctx->radios[ri], radiohex, sizeof(radiohex));
		snprintf(setl, sizeof(setl),
			 "set wireless.m11s%s.mesh_rssi_threshold='%d'",
			 radiohex, ctx->mesh_rssi_threshold);
		mesh_uci_batch_line(setl);
	}
	return mesh_restart_mesh(ctx);
}

int mesh_restart_mesh(struct mesh_ctx *ctx)
{
	static int in_restart;

	/* apply_mesh_params may call all_nodes_rssi_update; v7's restart_mesh
	 * does not call check_mesh_params, so do not recurse into wifi. */
	if (in_restart)
		return 0;
	in_restart = 1;
	mesh_log_debug(ctx, "restarting mesh");
	mesh_set_txpower_uci(ctx);
	mesh_mesh_gate_state(ctx);
	mesh_mobility_settings(ctx, "config");
	/* Phy-wide (rts/txq/aql) must be set before the vifs come up.
	 * On a multi-radio wiphy, setting rts after 5g is up breaks assoc. */
	mesh_mobility_settings(ctx, "phy");
	{
		/* plain wifi is down, network reload, up: the bridge goes
		 * down too. wifi reload applies only what changed. */
		char *argv[] = { "wifi", ctx->soft_wifi ? "reload" : NULL, NULL };
		mesh_run_capture(argv, NULL, 0);
	}
	/* Shared-wiphy (mt7996e): do not write phy/bridge/mesh_param
	 * until every AP and mesh iface reports ENABLED. */
	mesh_wait_for_wifi_enabled(ctx);
	/* wait_for_mesh: give mesh ifaces time to appear */
	{
		int tries;
		for (tries = 0; tries < 10; tries++) {
			mesh_get_mesh_iflist(ctx);
			if (ctx->iflist_count > 0)
				break;
			sleep(1);
		}
	}
	if (ctx->device[0])
		mesh_ensure_iface_arp_multicast(ctx, ctx->device);
	mesh_mobility_settings(ctx, "runtime");
	mesh_apply_mesh_params(ctx);
	in_restart = 0;
	return 0;
}

static int ends_with(const char *s, const char *tail)
{
	size_t n = strlen(s), t = strlen(tail);

	return n >= t && !strcmp(s + n - t, tail);
}

static int mesh_capable_phy(const char *phy)
{
	/* Stream: "mesh point" can sit past a 8–16KB truncation on Wi-Fi 7 phys */
	return mesh_phy_info_has(phy, "mesh point");
}

int mesh_auto_config(struct mesh_ctx *ctx)
{
	const char *dfs_etsi = "AD";
	int meshifenabled = 0;
	int wi, ri;
	char setl[256];
	int ifdisable = (ctx->mesh_gate_enable == 1 || ctx->mesh_gate_enable == 2) ? 0 : 1;

	mesh_log_debug(ctx, "Entering auto config....");

	if (mesh_check_requirements(ctx) != 0)
		return -1;

	snprintf(setl, sizeof(setl), "set dhcp.odhcpd.loglevel='%d'", ctx->odhcpd_log_level);
	mesh_uci_batch_line(setl);
	mesh_uci_batch_line("set dhcp.@dnsmasq[0].logfacility='-'");
	mesh_uci_batch_line("set dhcp.@dnsmasq[0].quietdhcp='1'");

	/* vxlan APs if enabled — v7 ~3811 */
	if (ctx->vtun_enable) {
		char show[8192];
		char *p, *line;
		if (mesh_uci_show_filter("wireless", "mode='ap'", show, sizeof(show)) == 0) {
			p = show;
			while ((line = strsep(&p, "\n")) != NULL) {
				char sect[96], device[64], key[128];
				int radio_index;

				/* filter joins matches with spaces; also split on space */
				if (!line[0])
					continue;
				/* each token may be a full wireless.*.mode='ap' line */
				{
					char *tok = line;
					char *sp;
					for (; tok && *tok; tok = sp ? sp + 1 : NULL) {
						sp = strchr(tok, ' ');
						if (sp)
							*sp = '\0';
						if (wifi_section_from_mode_line(tok, sect, sizeof(sect)) != 0) {
							if (!sp)
								break;
							continue;
						}
						snprintf(key, sizeof(key), "wireless.%s.device", sect);
						if (mesh_uci_get(key, device, sizeof(device)) != 0) {
							if (!sp)
								break;
							continue;
						}
						if (strncmp(device, "radio", 5)) {
							if (!sp)
								break;
							continue;
						}
						radio_index = atoi(device + 5);
						snprintf(setl, sizeof(setl),
							 "set wireless.vxradio%d=wifi-iface", radio_index);
						mesh_uci_batch_line(setl);
						snprintf(setl, sizeof(setl),
							 "set wireless.vxradio%d.device='radio%d'",
							 radio_index, radio_index);
						mesh_uci_batch_line(setl);
						snprintf(setl, sizeof(setl),
							 "set wireless.vxradio%d.network='vtunlan'", radio_index);
						mesh_uci_batch_line(setl);
						snprintf(setl, sizeof(setl),
							 "set wireless.vxradio%d.mode='ap'", radio_index);
						mesh_uci_batch_line(setl);
						snprintf(setl, sizeof(setl),
							 "set wireless.vxradio%d.ifname='vxradio%d'",
							 radio_index, radio_index);
						mesh_uci_batch_line(setl);
						snprintf(setl, sizeof(setl),
							 "set wireless.vxradio%d.ssid='%s'",
							 radio_index, ctx->vtun_base_ssid[0] ?
							 ctx->vtun_base_ssid : "VTunnel");
						mesh_uci_batch_line(setl);
						snprintf(setl, sizeof(setl),
							 "set wireless.vxradio%d.encryption='none'", radio_index);
						mesh_uci_batch_line(setl);
						snprintf(setl, sizeof(setl),
							 "set wireless.vxradio%d.disabled='%d'",
							 radio_index, ifdisable);
						mesh_uci_batch_line(setl);
						if (!sp)
							break;
					}
				}
			}
		}
	}

	mesh_refresh_bridgemac(ctx);
	mesh_get_wiphys(ctx);

	for (ri = 0; ri < ctx->radio_count; ri++) {
		snprintf(setl, sizeof(setl), "set wireless.%s.disabled='0'", ctx->radios[ri]);
		mesh_uci_batch_line(setl);
	}

	if (ctx->wiphy_count == 0) {
		mesh_log_err(ctx, "Unable to autoconfigure. No physical wireless interfaces found");
		return -1;
	}

	for (wi = 0; wi < ctx->wiphy_count; wi++) {
		const char *wiphy = ctx->wiphys[wi];
		int phyindex;
		char phyhex[8];

		if (!mesh_capable_phy(wiphy))
			continue;
		phyindex = phy_index_hex(wiphy);
		snprintf(phyhex, sizeof(phyhex), "%x", phyindex);

		/* mesh_phy_index is a decimal phy index (validated at startup) */
		if (ctx->mesh_phy_index[0] && atoi(ctx->mesh_phy_index) != phyindex) {
			mesh_log_info(ctx, "option mesh_phy_index [ %s ] does not match phyindex [ %d ] - skipping this wiphy",
				      ctx->mesh_phy_index, phyindex);
			continue;
		}

		for (ri = 0; ri < ctx->radio_count; ri++) {
			char radiophy[32];
			char radiohex[8];
			char mesh_ifname[64];
			char band[16];
			char mesh_band[16];
			char ucicountry[16];
			int radio_num;

			if (mesh_radiophy(ctx->radios[ri], radiophy, sizeof(radiophy)) != 0)
				continue;
			if (strcmp(radiophy, wiphy) != 0)
				continue;

			radio_index_str(ctx->radios[ri], radiohex, sizeof(radiohex));
			radio_num = (int)strtol(radiohex, NULL, 16);
			snprintf(mesh_ifname, sizeof(mesh_ifname), "%sr%sp%s",
				 ctx->mesh_basename, radiohex, phyhex);

			snprintf(setl, sizeof(setl), "set wireless.m11s%s=wifi-iface", radiohex);
			mesh_uci_batch_line(setl);
			snprintf(setl, sizeof(setl), "set wireless.m11s%s.device='radio%s'", radiohex, radiohex);
			/* device should be radioN decimal name from ctx->radios */
			snprintf(setl, sizeof(setl), "set wireless.m11s%s.device='%s'", radiohex, ctx->radios[ri]);
			mesh_uci_batch_line(setl);
			snprintf(setl, sizeof(setl), "set wireless.m11s%s.mode='mesh'", radiohex);
			mesh_uci_batch_line(setl);
			snprintf(setl, sizeof(setl), "set wireless.m11s%s.encryption='sae'", radiohex);
			mesh_uci_batch_line(setl);
			snprintf(setl, sizeof(setl), "set wireless.m11s%s.mesh_id='%s'", radiohex, ctx->auto_mesh_id);
			mesh_uci_batch_line(setl);
			snprintf(setl, sizeof(setl), "set wireless.m11s%s.key='%s'", radiohex, ctx->auto_mesh_key);
			mesh_uci_batch_line(setl);
			snprintf(setl, sizeof(setl), "set wireless.m11s%s.network='%s'", radiohex, ctx->auto_mesh_network);
			mesh_uci_batch_line(setl);
			snprintf(setl, sizeof(setl), "set wireless.m11s%s.ifname='%s'", radiohex, mesh_ifname);
			mesh_uci_batch_line(setl);
			snprintf(setl, sizeof(setl), "set wireless.m11s%s.mesh_rssi_threshold='%d'",
				 radiohex, ctx->mesh_rssi_threshold);
			mesh_uci_batch_line(setl);
			snprintf(setl, sizeof(setl), "set wireless.m11s%s.dtim_period='%d'",
				 radiohex, ctx->mesh_dtim_period);
			mesh_uci_batch_line(setl);
			snprintf(setl, sizeof(setl), "set wireless.%s.disabled='0'", ctx->radios[ri]);
			mesh_uci_batch_line(setl);
			/* v7 writes beacon_int='$mesh_beacon_interval' here, but that
			 * variable is empty at auto_config time (unset → hostapd
			 * default 100). Mobility later sets the mesh radio only. */
			snprintf(setl, sizeof(setl), "set wireless.%s.log_level='3'", ctx->radios[ri]);
			mesh_uci_batch_line(setl);

			snprintf(setl, sizeof(setl), "wireless.%s.country", ctx->radios[ri]);
			if (mesh_uci_get(setl, ucicountry, sizeof(ucicountry)) != 0)
				ucicountry[0] = '\0';
			/* trim to first token like v7 awk '{printf "%s", $1}' */
			{
				char *sp = strchr(ucicountry, ' ');
				if (sp)
					*sp = '\0';
			}
			if (!ctx->country[0] && !ucicountry[0]) {
				snprintf(setl, sizeof(setl), "set wireless.%s.country='%s'",
					 ctx->radios[ri], dfs_etsi);
				mesh_uci_batch_line(setl);
				mesh_log_warn(ctx, "WARNING - country code - not set, so setting to safe default....");
				mesh_log_warn(ctx, "Country code defaulting to [ DFS-ETSI ]....");
				snprintf(ctx->country, sizeof(ctx->country), "%s", dfs_etsi);
			}
			if (ctx->country[0]) {
				snprintf(setl, sizeof(setl), "set wireless.%s.country='%s'",
					 ctx->radios[ri], ctx->country);
				mesh_uci_batch_line(setl);
			}

			snprintf(setl, sizeof(setl), "wireless.%s.band", ctx->radios[ri]);
			if (mesh_uci_get(setl, band, sizeof(band)) != 0)
				band[0] = '\0';
			{
				char *sp = strchr(band, ' ');
				if (sp)
					*sp = '\0';
			}
			mesh_log_debug(ctx, "wireless.%s.band [ %s ]", ctx->radios[ri], band);

			snprintf(mesh_band, sizeof(mesh_band), "%s", ctx->auto_mesh_band);

			if (!strcmp(band, mesh_band) && !meshifenabled) {
				snprintf(setl, sizeof(setl), "set wireless.m11s%s.disabled='0'", radiohex);
				mesh_uci_batch_line(setl);
				if (!ctx->mesh_multi_interfaces_enabled)
					meshifenabled = 1;
				if (!ctx->active_mesh_ifname[0]) {
					snprintf(ctx->active_mesh_ifname,
						 sizeof(ctx->active_mesh_ifname), "%s", mesh_ifname);
					{
						char content[128];
						snprintf(content, sizeof(content),
							 "active_mesh_ifname=\"%s\"\n", mesh_ifname);
						mesh_file_write(MESH11SD_TMPDIR "/active_mesh_ifname", content);
					}
				}
			} else {
				snprintf(setl, sizeof(setl), "set wireless.m11s%s.disabled='1'", radiohex);
				mesh_uci_batch_line(setl);
			}

			if (!strcmp(band, "2g")) {
				char htmode[32], ht40[32];
				int to40 = ctx->channel_bandwidth_2g == 40;
				snprintf(setl, sizeof(setl), "wireless.%s.htmode", ctx->radios[ri]);
				if (mesh_uci_get(setl, htmode, sizeof(htmode)) == 0) {
					/* e.g. HE20 <-> HE40, as channel_bandwidth_2g says */
					char *h;
					snprintf(ht40, sizeof(ht40), "%s", htmode);
					h = strstr(ht40, to40 ? "20" : "40");
					if (h) {
						h[0] = to40 ? '4' : '2';
						h[1] = '0';
					}
					if (ctx->country[0]) {
						snprintf(setl, sizeof(setl), "set wireless.%s.noscan='%d'",
							 ctx->radios[ri], to40);
						mesh_uci_batch_line(setl);
						snprintf(setl, sizeof(setl), "set wireless.%s.htmode='%s'",
							 ctx->radios[ri], ht40);
						mesh_uci_batch_line(setl);
					}
				}
			}

			if (!strcmp(band, "2g") && !strcmp(ctx->portal_channel, "auto")) {
				/* deterministic channel from factory/device mac */
				unsigned char seed = 9;
				int chan = 1;
				const char *mac = ctx->devicemac[0] ? ctx->devicemac : ctx->factory_mac;
				if (mac[0]) {
					char hash[72];
					if (mesh_sha256_hex(mac, hash, sizeof(hash)) == 0) {
						char c = hash[strlen(hash) - 1];
						if (c >= '0' && c <= '9')
							chan = (c - '0') % 13 + 1;
						else if (c >= 'a' && c <= 'f')
							chan = ((c - 'a') + 10) % 13 + 1;
					}
				}
				(void)seed;
				snprintf(setl, sizeof(setl), "set wireless.%s.channel='%d'",
					 ctx->radios[ri], chan);
				mesh_uci_batch_line(setl);
			} else if (!strcmp(band, "2g") &&
				   strcmp(ctx->portal_channel, "auto") &&
				   strcmp(ctx->portal_channel, "default")) {
				int chan = atoi(ctx->portal_channel);
				if (chan > 13)
					chan = 13;
				if (chan <= 0)
					chan = 1;
				snprintf(setl, sizeof(setl), "set wireless.%s.channel='%d'",
					 ctx->radios[ri], chan);
				mesh_uci_batch_line(setl);
			}
			(void)radio_num;
		}
	}

	/* AP ssid suffix + encryption — v7 ~4040-4100 */
	{
		char *p, *line;
		char suffix[8] = "0000";
		int ifindex = 0;
		const char *enc_type = "none";
		const char *vx_enc = "none";
		char *uargv[] = { "uci", "show", "wireless", NULL };
		char raw[16384];

		if (ctx->factory_mac[0] && strlen(ctx->factory_mac) >= 17) {
			snprintf(suffix, sizeof(suffix), "%c%c%c%c",
				 ctx->factory_mac[12], ctx->factory_mac[13],
				 ctx->factory_mac[15], ctx->factory_mac[16]);
		}

		switch (ctx->mesh_gate_encryption) {
		case 1: enc_type = "sae"; break;
		case 2: enc_type = "sae-mixed+aes"; break;
		case 3: enc_type = "psk2+aes"; break;
		case 4: enc_type = "owe"; break;
		default: enc_type = "none"; break;
		}
		switch (ctx->vtun_gate_encryption) {
		case 1: vx_enc = "sae"; break;
		case 2: vx_enc = "sae-mixed+aes"; break;
		case 3: vx_enc = "psk2+aes"; break;
		case 4: vx_enc = "owe"; break;
		default: vx_enc = "none"; break;
		}

		snprintf(setl, sizeof(setl), "set system.@system[0].hostname='meshnode-%s'", suffix);
		mesh_uci_batch_line(setl);
		{
			char *argv[] = { "/sbin/service", "system", "restart", NULL };
			mesh_run_capture(argv, NULL, 0);
		}

		/* First pass: ifname + ssid (v7 walks aplist twice) */
		if (mesh_run_capture(uargv, raw, sizeof(raw)) == 0) {
			p = raw;
			while ((line = strsep(&p, "\n")) != NULL) {
				char sect[96], radio[64], band[16], ssid[64], ifname[64];
				char ssid_tail[48];
				char phy[32], phyhex[8], radiohex[8], key[128];
				int is_vx;

				if (!strstr(line, ".mode='ap'") && !strstr(line, ".mode=ap"))
					continue;
				if (wifi_section_from_mode_line(line, sect, sizeof(sect)) != 0)
					continue;
				is_vx = strstr(sect, "vxradio") != NULL;
				snprintf(key, sizeof(key), "wireless.%s.device", sect);
				if (mesh_uci_get(key, radio, sizeof(radio)) != 0)
					continue;
				mesh_radiophy(radio, phy, sizeof(phy));
				snprintf(phyhex, sizeof(phyhex), "%x", phy_index_hex(phy));
				radio_index_str(radio, radiohex, sizeof(radiohex));
				snprintf(key, sizeof(key), "wireless.%s.band", radio);
				if (mesh_uci_get(key, band, sizeof(band)) != 0)
					band[0] = '\0';
				{
					char *sp = strchr(band, ' ');
					if (sp)
						*sp = '\0';
				}
				snprintf(key, sizeof(key), "wireless.%s.ssid", sect);
				if (mesh_uci_get(key, ssid, sizeof(ssid)) != 0)
					ssid[0] = '\0';
				snprintf(key, sizeof(key), "wireless.%s.ifname", sect);
				if (mesh_uci_get(key, ifname, sizeof(ifname)) != 0 || !ifname[0]) {
					snprintf(ifname, sizeof(ifname), "%s-ap%d",
						 phy[0] ? phy : "phy0", ifindex);
					ifindex++;
					snprintf(setl, sizeof(setl),
						 "set wireless.%s.ifname='%s'", sect, ifname);
					mesh_uci_batch_line(setl);
				}
				snprintf(ssid_tail, sizeof(ssid_tail), "-%s-%s-r%sp%s",
					 band, suffix, radiohex, phyhex);
				if (!is_vx && strcmp(ssid, ctx->vtun_base_ssid) != 0 &&
				    ctx->mesh_gate_base_ssid[0]) {
					/* Name a user SSID that is replaced, so it is
					 * clear how to keep it. */
					size_t bl = strlen(ctx->mesh_gate_base_ssid);

					if (ssid[0] && strcmp(ssid, "OpenWrt") != 0 &&
					    strncmp(ssid, ctx->mesh_gate_base_ssid, bl) != 0)
						mesh_log_notice(ctx, "AP [ %s ] ssid [ %s ] replaced by [ %s ], set option keep_system_ssids 1 to keep it",
								sect, ssid, ctx->mesh_gate_base_ssid);
					snprintf(ssid, sizeof(ssid), "%s", ctx->mesh_gate_base_ssid);
				} else if (!ssid[0] || (!is_vx && strcmp(ssid, "OpenWrt") == 0)) {
					/* A stock OpenWrt SSID is always replaced,
					 * even when keep_system_ssids is 1. */
					snprintf(ssid, sizeof(ssid), "MeshGate");
				}
				/* A kept SSID may already carry this node's suffix.
				 * An SSID is at most 32 bytes, so shorten the base. */
				if (ctx->ssid_suffix_enable && !ends_with(ssid, ssid_tail)) {
					if (strlen(ssid) + strlen(ssid_tail) > 32)
						ssid[32 - strlen(ssid_tail)] = '\0';
					snprintf(setl, sizeof(setl),
						 "set wireless.%s.ssid='%s%s'",
						 sect, ssid, ssid_tail);
				} else {
					snprintf(setl, sizeof(setl),
						 "set wireless.%s.ssid='%s'", sect, ssid);
				}
				mesh_uci_batch_line(setl);
			}
		}

		/* Second pass: encryption + key */
		if (mesh_run_capture(uargv, raw, sizeof(raw)) == 0) {
			p = raw;
			while ((line = strsep(&p, "\n")) != NULL) {
				char sect[96], key[128];
				int is_vx;

				if (!strstr(line, ".mode='ap'") && !strstr(line, ".mode=ap"))
					continue;
				if (wifi_section_from_mode_line(line, sect, sizeof(sect)) != 0)
					continue;
				is_vx = strstr(sect, "vxradio") != NULL;
				if (!is_vx) {
					snprintf(setl, sizeof(setl),
						 "set wireless.%s.encryption='%s'", sect, enc_type);
					mesh_uci_batch_line(setl);
					if (ctx->mesh_gate_key[0]) {
						snprintf(setl, sizeof(setl),
							 "set wireless.%s.key='%s'",
							 sect, ctx->mesh_gate_key);
						mesh_uci_batch_line(setl);
					}
				} else {
					snprintf(setl, sizeof(setl),
						 "set wireless.%s.encryption='%s'", sect, vx_enc);
					mesh_uci_batch_line(setl);
					if (ctx->vtun_gate_key[0]) {
						snprintf(setl, sizeof(setl),
							 "set wireless.%s.key='%s'",
							 sect, ctx->vtun_gate_key);
						mesh_uci_batch_line(setl);
					}
				}
			}
		}
	}

	mesh_mesh_gate_state(ctx);
	/* v7 ~10925 lives in autostartup; also apply here so auto_config test
	 * (flag created after daemon start) still gets portal IPv4 before wifi. */
	if (ctx->portal_detect != 5)
		mesh_apply_portal_ipv4(ctx);
	/* Stage the walk MACs now that the wifi-ifaces exist, so the wifi
	 * below brings every vif up on its final MAC and the first loop
	 * pass has nothing left to change. A second wifi reload onto new
	 * MACs leaves the ath11k 5g AP without beacons. */
	mesh_reserve_bridge_macs(ctx);
	mesh_fixup_wireless_macaddrs(ctx);
	/* mobility config (incl. MLO/driver beacon override) before wifi */
	mesh_mobility_settings(ctx, "config");
	mesh_restart_mesh(ctx);
	mesh_log_debug(ctx, "auto config complete....");
	mesh_log_info(ctx, "auto_config: mesh bring-up done (wifi applied)");
	return 0;
}

/* v7 ~11225: set mesh/AP macaddr in UCI before wifi so runtime MAC walk
 * is a no-op. v7 runs this every loop pass (its macfixup gate is
 * commented out) and only fills options that are unset; the AP MACs
 * come from the walk's maclist, so the two always agree. These options
 * are never committed (see mesh_commit_portal_config). */
int mesh_fixup_wireless_macaddrs(struct mesh_ctx *ctx)
{
	char *p, *line;
	int did = 0;
	if (!ctx->factory_mac[0])
		mesh_get_factory_mac(ctx, ctx->factory_mac, sizeof(ctx->factory_mac));
	if (!ctx->factory_mac[0])
		return -1;

	mesh_refresh_bridgemac(ctx);
	mesh_get_wiphys(ctx);

	/* Mesh ifaces: factory MAC when unset and commit_all=0 */
	for (int ri = 0; ri < ctx->radio_count; ri++) {
		char radiohex[8], sect[32], key[96], cur[64], ifn[64], setl[160];
		const char *radio = ctx->radios[ri];
		const char *digits = radio;

		if (!strncmp(radio, "radio", 5))
			digits = radio + 5;
		snprintf(radiohex, sizeof(radiohex), "%x", atoi(digits));
		snprintf(sect, sizeof(sect), "m11s%s", radiohex);
		snprintf(key, sizeof(key), "wireless.%s.macaddr", sect);
		if (mesh_uci_get(key, cur, sizeof(cur)) == 0 && cur[0])
			continue;
		if (ctx->commit_all != 0)
			continue;
		/* section must exist */
		snprintf(key, sizeof(key), "wireless.%s", sect);
		if (mesh_uci_get(key, cur, sizeof(cur)) != 0)
			continue;
		snprintf(key, sizeof(key), "wireless.%s.ifname", sect);
		if (mesh_uci_get(key, ifn, sizeof(ifn)) != 0)
			ifn[0] = '\0';
		snprintf(setl, sizeof(setl), "set wireless.%s.macaddr='%s'",
			 sect, ctx->factory_mac);
		mesh_uci_batch_line(setl);
		mesh_log_notice(ctx, "Setting mac address of mesh interface %s to [ %s ]",
				ifn[0] ? ifn : sect, ctx->factory_mac);
		ctx->changed = 1;
		did = 1;
	}

	/* AP ifaces: indexed LA MAC when unset and commit_all=0 (v7 ~11252) */
	{
		char *uargv[] = { "uci", "show", "wireless", NULL };
		char raw[16384];
		if (mesh_run_capture(uargv, raw, sizeof(raw)) == 0) {
			p = raw;
			while ((line = strsep(&p, "\n")) != NULL) {
				char sect[96], key[128], cur[64], ifn[64], want[32], setl[160];
				char *dot, *dot2, *eq;
				if (!strstr(line, ".mode='ap'") && !strstr(line, ".mode=ap"))
					continue;
				dot = strchr(line, '.');
				if (!dot)
					continue;
				dot2 = strchr(dot + 1, '.');
				eq = strchr(line, '=');
				if (!dot2 || !eq || dot2 > eq)
					continue;
				{
					size_t n = (size_t)(dot2 - (dot + 1));
					if (n >= sizeof(sect))
						n = sizeof(sect) - 1;
					memcpy(sect, dot + 1, n);
					sect[n] = '\0';
				}
				if (!sect[0])
					continue;
				snprintf(key, sizeof(key), "wireless.%s.macaddr", sect);
				if (mesh_uci_get(key, cur, sizeof(cur)) == 0 && cur[0])
					continue;
				if (ctx->commit_all != 0)
					continue;
				snprintf(key, sizeof(key), "wireless.%s.ifname", sect);
				if (mesh_uci_get(key, ifn, sizeof(ifn)) != 0 || !ifn[0])
					continue;
				if (mesh_get_indexed_mac(ctx, ifn, want, sizeof(want)) < 0)
					continue;
				snprintf(setl, sizeof(setl), "set wireless.%s.macaddr='%s'",
					 sect, want);
				mesh_uci_batch_line(setl);
				mesh_log_notice(ctx, "Setting mac address of %s to [ %s ]",
						ifn, want);
				/* v7 leaves changed alone for AP (firstloop covers it) */
				did = 1;
			}
		}
	}

	ctx->macfixup = 1;
	return did;
}
