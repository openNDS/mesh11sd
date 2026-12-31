/* SPDX-License-Identifier: GPL-2.0-or-later
 * Chunk 5: portal detect, peer/portal handoff, watchdog, ULA (v7-faithful).
 * Peer handoff sets network.<zone>.proto='dhcp' (not none), as v7.
 */
#include "mesh11sd.h"
#include <ctype.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>

static void write_is_portal(struct mesh_ctx *ctx)
{
	char content[160];

	snprintf(content, sizeof(content),
		 "is_portal=\"%s\"; detected_state=\"%s\"\n",
		 ctx->is_portal, ctx->detected_state);
	mesh_file_write(MESH11SD_TMPDIR "/is_portal", content);
}

static int iface_is_up(const char *ifname)
{
	char out[512];
	char *argv[] = { "ip", "link", "show", (char *)ifname, NULL };

	if (!ifname[0] || mesh_run_capture(argv, out, sizeof(out)) != 0)
		return 0;
	return strstr(out, "state UP") || strstr(out, "state UNKNOWN");
}

static void service_cmd(const char *svc, const char *action)
{
	char *argv[] = { "/sbin/service", (char *)svc, (char *)action, NULL };
	mesh_run_capture(argv, NULL, 0);
	if (!strcmp(svc, "network"))
		mesh_network_mark_applied();
}

/* v7: dnsmasq restart must not block — with br-lan down it waits forever */
static void service_cmd_bg(const char *svc, const char *action)
{
	pid_t pid = fork();
	if (pid == 0) {
		char *argv[] = { "/sbin/service", (char *)svc, (char *)action, NULL };
		int dn = open("/dev/null", O_RDWR);
		if (dn >= 0) {
			dup2(dn, 0); dup2(dn, 1); dup2(dn, 2);
			if (dn > 2) close(dn);
		}
		execvp(argv[0], argv);
		_exit(127);
	}
}

/* Stage one uci line with one %s argument (as cpe.c) */
static void stage(const char *fmt, const char *arg)
{
	char line[256];

	snprintf(line, sizeof(line), fmt, arg);
	mesh_uci_batch_line(line);
}

/* SIGTERM the udhcpc netifd runs on the mesh bridge, if any */
static void stop_bridge_udhcpc(struct mesh_ctx *ctx)
{
	char path[128];
	FILE *f;
	int pid = 0;

	snprintf(path, sizeof(path), "/var/run/udhcpc-%s.pid", ctx->device);
	f = fopen(path, "r");
	if (!f)
		return;
	if (fscanf(f, "%d", &pid) == 1 && pid > 0)
		kill(pid, SIGTERM);
	fclose(f);
}

/*
 * v7 manage_opennds. With manage_opennds_startup on (the default) and
 * opennds installed: "stop" disables its autostart and stops it (a peer),
 * "start" or "restart" restarts it (a portal or a CPE).
 */
void mesh_manage_opennds(struct mesh_ctx *ctx, const char *action)
{
	char *enabled[] = { "/etc/init.d/opennds", "enabled", NULL };
	char *running[] = { "/etc/init.d/opennds", "running", NULL };

	if (!ctx->manage_opennds_startup || !action)
		return;
	if (access("/etc/init.d/opennds", X_OK) != 0)
		return;
	if (!strcmp(action, "stop")) {
		if (mesh_run_capture(enabled, NULL, 0) == 0) {
			mesh_log_debug(ctx, "Disabling auto-startup of opennds");
			service_cmd("opennds", "disable");
		}
		if (mesh_run_capture(running, NULL, 0) == 0) {
			mesh_log_debug(ctx, "The opennds daemon is running, stopping it");
			service_cmd("opennds", "stop");
		}
		return;
	}
	mesh_log_debug(ctx, "Restarting the opennds daemon");
	service_cmd_bg("opennds", "restart");
}


/* Split a portal ULA (fdxx:xxxx:xxxx:subnet::1 or the same with /64)
 * into the /48 base and the 4th hextet. Keeps the hextet text as-is so
 * leading zeros are not dropped. */
int mesh_ula_parts_from_addr(const char *addr, char *base, size_t baselen,
			     char *subnet, size_t subnetlen)
{
	char tmp[128];
	char *slash, *tp, *tok;
	char *h[8];
	int n = 0;

	if (!addr || !addr[0])
		return -1;
	snprintf(tmp, sizeof(tmp), "%s", addr);
	slash = strchr(tmp, '/');
	if (slash)
		*slash = '\0';
	tp = tmp;
	while (n < 8 && (tok = strsep(&tp, ":")) != NULL)
		h[n++] = tok;
	/* Need four leading hextets before any "::" compression hole. */
	if (n < 4 || !h[0][0] || !h[1][0] || !h[2][0] || !h[3][0])
		return -1;
	if (base && baselen)
		snprintf(base, baselen, "%s:%s:%s", h[0], h[1], h[2]);
	if (subnet && subnetlen)
		snprintf(subnet, subnetlen, "%s", h[3]);
	return 0;
}

static void apply_ula_from_portal_addr(struct mesh_ctx *ctx, const char *addr)
{
	char base[32], subnet[8];

	if (mesh_ula_parts_from_addr(addr, base, sizeof(base),
				     subnet, sizeof(subnet)) != 0)
		return;
	snprintf(ctx->ula_base, sizeof(ctx->ula_base), "%s", base);
	snprintf(ctx->ula_subnet, sizeof(ctx->ula_subnet), "%s", subnet);
}

int mesh_set_ula_prefix(struct mesh_ctx *ctx, const char *mode)
{
	char factory_hash[72];
	char current[64] = "";
	char preconf[64] = "";
	char setl[160];
	const char *id = ctx->auto_mesh_id;

	if (!mode || !mode[0])
		return 1;
	if (!ctx->factory_mac[0])
		mesh_get_factory_mac(ctx, ctx->factory_mac, sizeof(ctx->factory_mac));
	/* v7: factory_hash=$(echo "$factory_mac" | sha256sum) — newline in digest */
	if (mesh_sha256_hex_echo(ctx->factory_mac, factory_hash, sizeof(factory_hash)) != 0)
		snprintf(factory_hash, sizeof(factory_hash), "%s", ctx->factory_mac);

	mesh_uci_get("network.globals.ula_prefix", current, sizeof(current));

	if (!strcmp(mode, "revert")) {
		/* preconf from backup file if present */
		FILE *f = fopen("/etc/config/network_mesh11sd_default", "r");
		if (!f)
			f = fopen("/etc/config/network", "r");
		if (f) {
			char line[256];
			while (fgets(line, sizeof(line), f)) {
				char *p = strstr(line, "ula_prefix");
				if (!p)
					continue;
				p = strchr(line, '\'');
				if (p) {
					char *e = strchr(p + 1, '\'');
					if (e) {
						*e = '\0';
						snprintf(preconf, sizeof(preconf), "%s", p + 1);
					}
				}
				break;
			}
			fclose(f);
		}
		snprintf(ctx->ula_prefix, sizeof(ctx->ula_prefix), "%s", preconf);
	} else if (!strcmp(mode, "set") || !strcmp(mode, "get")) {
		char first[4], second[8], third[8];
		/* v7: auto_mesh_id:9:2, :11:4, :15:4 (0-based offsets in ash are 1-based substr) */
		/* ash ${var:9:2} is 0-based from offset 9 */
		size_t n = strlen(id);
		snprintf(first, sizeof(first), "%.2s", n > 9 ? id + 9 : "00");
		snprintf(second, sizeof(second), "%.4s", n > 11 ? id + 11 : "0000");
		snprintf(third, sizeof(third), "%.4s", n > 15 ? id + 15 : "0000");
		snprintf(ctx->ula_subnet, sizeof(ctx->ula_subnet), "%.4s",
			 strlen(factory_hash) > 24 ? factory_hash + 20 : "0000");
		snprintf(ctx->ula_vxsubnet, sizeof(ctx->ula_vxsubnet), "%.4s",
			 strlen(factory_hash) > 29 ? factory_hash + 25 : "0000");
		snprintf(ctx->ula_base, sizeof(ctx->ula_base), "fd%s:%s:%s", first, second, third);
		snprintf(ctx->ula_prefix, sizeof(ctx->ula_prefix), "%s::/48", ctx->ula_base);
	} else {
		return 1;
	}

	if (strcmp(mode, "get") != 0 &&
	    (!current[0] || strcmp(current, ctx->ula_prefix) != 0)) {
		snprintf(setl, sizeof(setl), "set network.globals.ula_prefix='%s'",
			 ctx->ula_prefix);
		mesh_uci_batch_line(setl);
		/* v7 also writes ip6hint on revert/set; it does not set ip6assign here. */
		if (ctx->ula_subnet[0]) {
			snprintf(setl, sizeof(setl), "set network.%s.ip6hint='%s'",
				 ctx->auto_mesh_network, ctx->ula_subnet);
			mesh_uci_batch_line(setl);
		}
		/* Only a portal should have netifd assign a local /64. Doing this
		 * on revert makes a peer keep preconf:hint::1 and can leave odhcpd
		 * advertising the old portal prefix. */
		if (!strcmp(mode, "set")) {
			snprintf(setl, sizeof(setl), "set network.%s.ip6assign='64'",
				 ctx->auto_mesh_network);
			mesh_uci_batch_line(setl);
		}
		mesh_log_debug(ctx, "ULA prefix set to %s (LAN hint: %s, VXLAN hint: %s)",
			       ctx->ula_prefix, ctx->ula_subnet, ctx->ula_vxsubnet);
	}
	return 0;
}

static int ping_portal(struct mesh_ctx *ctx, const char *addr)
{
	(void)ctx;
	return mesh_portal_probe(addr) == 0 ? 0 : 1;
}

int mesh_get_portal_ula(struct mesh_ctx *ctx, const char *mode)
{
	char m[16];

	mesh_set_ula_prefix(ctx, "get");
	snprintf(m, sizeof(m), "%s", mode && mode[0] ? mode : "get");

	if (!strcmp(ctx->detected_state, "portal")) {
		snprintf(ctx->portal_ula, sizeof(ctx->portal_ula), "%s:%s::1",
			 ctx->ula_base, ctx->ula_subnet);
		ctx->link_to_portal = 0;
		ctx->portal_metric = 0;
		ctx->portal_hops = 0;
		{
			char content[192];
			snprintf(content, sizeof(content),
				 "portal_ula=\"%s\"; ula_subnet=\"%s\"; portal_mac=\"%s\"; metric=0; hops=0\n",
				 ctx->portal_ula, ctx->ula_subnet, ctx->factory_mac);
			mesh_file_write(MESH11SD_TMPDIR "/active_portal", content);
		}
		return 0;
	}

	/* Each probe of a dead portal costs up to 20 s per candidate, and
	 * many steps ask for the portal in one pass. Once discovery has
	 * failed in this pass, report the failure without probing again,
	 * so the loop gets back to the upstream check in good time. */
	if (ctx->loop_seq && ctx->portal_fail_seq == ctx->loop_seq) {
		ctx->link_to_portal = 1;
		return 1;
	}

	if (!strcmp(m, "get") && access(MESH11SD_TMPDIR "/active_portal", R_OK) == 0) {
		FILE *f = fopen(MESH11SD_TMPDIR "/active_portal", "r");
		char line[256];
		if (f && fgets(line, sizeof(line), f)) {
			char *p = strstr(line, "portal_ula=\"");
			if (p)
				sscanf(p + 12, "%63[^\"]", ctx->portal_ula);
			p = strstr(line, "metric=");
			if (p)
				ctx->portal_metric = atoi(p + 7);
			p = strstr(line, "hops=");
			if (p)
				ctx->portal_hops = atoi(p + 5);
			p = strstr(line, "portal_mac=\"");
			if (p)
				sscanf(p + 12, "%31[^\"]", ctx->portal_mac);
			p = strstr(line, "ula_subnet=\"");
			if (p)
				sscanf(p + 12, "%7[^\"]", ctx->ula_subnet);
			if (mesh_portal_hint_check(ctx->portal_ula, ctx->portal_mac) == 0)
				ctx->link_to_portal = 1;
			else
				ctx->link_to_portal = ping_portal(ctx, ctx->portal_ula);
			if (ctx->link_to_portal == 0) {
				/* set_ula_prefix get just overwrote ula_subnet with
				 * this node's factory-hash hint. Use the selected
				 * portal's 4th hextet, as v7 does by sourcing
				 * active_portal after that get. */
				apply_ula_from_portal_addr(ctx, ctx->portal_ula);
				fclose(f);
				return 0;
			}
			snprintf(m, sizeof(m), "discover");
		}
		if (f)
			fclose(f);
		else
			snprintf(m, sizeof(m), "discover");
	} else if (!strcmp(m, "get")) {
		snprintf(m, sizeof(m), "discover");
	}

	if (!strcmp(m, "discover")) {
		if (mesh_portal_ula_discover(ctx) == 0)
			return 0;
		ctx->portal_fail_seq = ctx->loop_seq;
		return 1;
	}
	return 1;
}

/* Look for a router neighbour on the wan device. Fills v6/v4 with the
 * first one found and returns 0 if there is an upstream. */
static int wan_upstream(char *up_zone, size_t zlen, char *v6, size_t v6len,
			char *v4, size_t v4len)
{
	char out[4096];

	(void)v6len;
	(void)v4len;
	v6[0] = '\0';
	v4[0] = '\0';
	up_zone[0] = '\0';
	mesh_uci_get("network.wan.device", up_zone, zlen);
	if (!up_zone[0] || !iface_is_up(up_zone))
		return 1;
	{
		char *argv6[] = { "ip", "-6", "neigh", NULL };
		char *argv4[] = { "ip", "-4", "neigh", NULL };
		if (mesh_run_capture(argv6, out, sizeof(out)) == 0) {
			char *p = out, *line;
			while ((line = strsep(&p, "\n")) != NULL) {
				if (!strstr(line, up_zone) || !strstr(line, "router"))
					continue;
				if (!strncmp(line, "fe80:", 5))
					continue;
				sscanf(line, "%255s", v6);
				break;
			}
		}
		if (mesh_run_capture(argv4, out, sizeof(out)) == 0) {
			char *p = out, *line;
			while ((line = strsep(&p, "\n")) != NULL) {
				if (!strstr(line, up_zone))
					continue;
				sscanf(line, "%63s", v4);
				break;
			}
		}
	}
	return (v6[0] || v4[0]) ? 0 : 1;
}

int mesh_wan_upstream_present(struct mesh_ctx *ctx)
{
	char zone[64], v6[256], v4[64];

	(void)ctx;
	return wan_upstream(zone, sizeof(zone), v6, sizeof(v6), v4, sizeof(v4)) == 0;
}

int mesh_get_portal_state(struct mesh_ctx *ctx)
{
	char up_zone[64] = "";
	char default_ipv6[256] = "";
	char default_ipv4[64] = "";
	char out[4096];

	if (ctx->firstloop)
		return 0;

	mesh_log_debug(ctx, "In get_portal_state. firstloop=%d...", ctx->firstloop);
	ctx->is_portal[0] = '\0';

	if (ctx->portal_detect == 0) {
		snprintf(ctx->is_portal, sizeof(ctx->is_portal), "forced");
		snprintf(ctx->detected_state, sizeof(ctx->detected_state), "portal");
		write_is_portal(ctx);
		return 0;
	}
	if (ctx->portal_detect == 3) {
		/* v7 detect_cpe_upstream: default route via the mesh on br-wan */
		if (mesh_detect_cpe_upstream(ctx) == 0) {
			snprintf(ctx->is_portal, sizeof(ctx->is_portal), "detected");
			mesh_log_debug(ctx, "Node has upstream gateway(s), zone [ %s ], [ %s ], [ %s ]",
				       ctx->up_zone, ctx->default_ipv6_gw, ctx->default_ipv4_gw);
		}
		snprintf(ctx->detected_state, sizeof(ctx->detected_state), "peer");
		mesh_log_debug(ctx, "CPE mode...");
		write_is_portal(ctx);
		return 0;
	}
	if (ctx->portal_detect == 4) {
		/* MBP: always the portal (v7). The upstream router check only
		 * sets is_portal; an IPv4-only router often has no route on
		 * lan yet, and a half portal, half peer node hides the
		 * portal ULA from the mode 5 peers. */
		if (mesh_detect_mbp_upstream(ctx) == 0) {
			snprintf(ctx->is_portal, sizeof(ctx->is_portal), "detected");
			mesh_log_debug(ctx, "Node has upstream gateway(s), zone [ %s ], [ %s ], [ %s ]",
				       ctx->up_zone, ctx->default_ipv6_gw, ctx->default_ipv4_gw);
		} else {
			snprintf(ctx->is_portal, sizeof(ctx->is_portal), "forced");
		}
		snprintf(ctx->detected_state, sizeof(ctx->detected_state), "portal");
		write_is_portal(ctx);
		return 0;
	}
	if (ctx->portal_detect == 5) {
		snprintf(ctx->detected_state, sizeof(ctx->detected_state), "peer");
		write_is_portal(ctx);
		return 0;
	}

	/* portal_detect 1 (auto) */
	wan_upstream(up_zone, sizeof(up_zone), default_ipv6, sizeof(default_ipv6),
		     default_ipv4, sizeof(default_ipv4));

	if (default_ipv6[0] || default_ipv4[0]) {
		snprintf(ctx->is_portal, sizeof(ctx->is_portal), "detected");
		snprintf(ctx->detected_state, sizeof(ctx->detected_state), "portal");
		mesh_log_debug(ctx, "Node has upstream gateway(s), zone [ %s ]", up_zone);
	} else {
		/* look on backhaul */
		char br_zone[64];
		char key[96];
		int retry;

		snprintf(key, sizeof(key), "network.%s.device", ctx->auto_mesh_network);
		if (mesh_uci_get(key, br_zone, sizeof(br_zone)) != 0 || !br_zone[0])
			snprintf(br_zone, sizeof(br_zone), "br-%s", ctx->auto_mesh_network);
		ctx->is_portal[0] = '\0';
		for (retry = 1; retry <= 4; retry++) {
			char status[16];
			mesh_log_debug(ctx, "Portal upstream link check  [%s] - iteration [ %d ] ....",
				       br_zone, retry - 1);
			mesh_wait_for_interface(ctx, br_zone, status, sizeof(status));
			if (!strcmp(status, "up")) {
				char *argv[] = { "ip", "-6", "neigh", NULL };
				if (mesh_run_capture(argv, out, sizeof(out)) == 0) {
					char *p = out, *line;
					while ((line = strsep(&p, "\n")) != NULL) {
						char addr[64];
						if (!strstr(line, br_zone) || !strstr(line, "router"))
							continue;
						if (!strncmp(line, "fe80:", 5))
							continue;
						sscanf(line, "%63s", addr);
						snprintf(default_ipv6, sizeof(default_ipv6), "%s", addr);
						break;
					}
				}
				if (!default_ipv6[0])
					mesh_get_portal_ula(ctx, "discover");
				if (default_ipv6[0] || (ctx->portal_ula[0] && ctx->link_to_portal == 0)) {
					snprintf(ctx->is_portal, sizeof(ctx->is_portal), "backhaul");
					snprintf(ctx->detected_state, sizeof(ctx->detected_state), "peer");
					break;
				}
			}
		}
		if (!ctx->detected_state[0] ||
		    (!ctx->is_portal[0] && strcmp(ctx->detected_state, "portal") != 0))
			snprintf(ctx->detected_state, sizeof(ctx->detected_state), "peer");
	}

	write_is_portal(ctx);
	return 0;
}

int mesh_restore_ipv4(struct mesh_ctx *ctx)
{
	char key[96], config_ip[64], config_mask[64], out[2048];
	char *slash;
	char *argv[] = { "ip", "-4", "addr", "show", "dev", ctx->device, NULL };

	snprintf(key, sizeof(key), "network.%s.ipaddr", ctx->auto_mesh_network);
	if (mesh_uci_get(key, config_ip, sizeof(config_ip)) != 0 || !config_ip[0])
		return 0;
	/* stock list form may be 192.168.1.1/24 */
	slash = strchr(config_ip, '/');
	if (slash)
		*slash = '\0';
	snprintf(key, sizeof(key), "network.%s.netmask", ctx->auto_mesh_network);
	if (mesh_uci_get(key, config_mask, sizeof(config_mask)) != 0)
		snprintf(config_mask, sizeof(config_mask), "255.255.255.0");

	/* Drop any other global IPv4 on the bridge (e.g. stale .102 from a
	 * prior non-idempotent generate) so we replace rather than stack. */
	if (mesh_run_capture(argv, out, sizeof(out)) == 0) {
		char *p = out, *line;
		while ((line = strsep(&p, "\n")) != NULL) {
			char ip[64], pfx[16];
			const char *inet;
			char *sp;
			if (!(inet = strstr(line, "inet ")))
				continue;
			inet += 5;
			while (*inet == ' ')
				inet++;
			snprintf(ip, sizeof(ip), "%s", inet);
			sp = strchr(ip, ' ');
			if (sp)
				*sp = '\0';
			sp = strchr(ip, '/');
			if (sp) {
				snprintf(pfx, sizeof(pfx), "%s", sp + 1);
				*sp = '\0';
			} else {
				pfx[0] = '\0';
			}
			if (!strcmp(ip, config_ip))
				continue;
			{
				char cidr[80];
				char *del[] = { "ip", "addr", "del", cidr, "dev",
						ctx->device, NULL };
				if (pfx[0])
					snprintf(cidr, sizeof(cidr), "%s/%s", ip, pfx);
				else
					snprintf(cidr, sizeof(cidr), "%s", ip);
				mesh_run_capture(del, NULL, 0);
			}
		}
	}
	/* Re-read: if config_ip is present we are done (v7 no-op path) */
	if (mesh_run_capture(argv, out, sizeof(out)) == 0 && strstr(out, config_ip))
		return 0;
	{
		char cidr[80];
		int prefix = 24;
		if (!strcmp(config_mask, "255.255.255.0"))
			prefix = 24;
		else if (!strcmp(config_mask, "255.255.0.0"))
			prefix = 16;
		snprintf(cidr, sizeof(cidr), "%s/%d", config_ip, prefix);
		{
			char *a[] = { "ip", "addr", "add", cidr, "dev", ctx->device, NULL };
			mesh_run_capture(a, NULL, 0);
		}
		mesh_ensure_iface_arp_multicast(ctx, ctx->device);
	}
	return 0;
}

/*
 * Peer values in network and dhcp, staged uncommitted. Used by the peer
 * handoff and, when the last role was peer, before the startup network
 * restart so the handoff finds nothing to reload.
 */
void mesh_peer_stage_uci(struct mesh_ctx *ctx)
{
	const char *net = ctx->auto_mesh_network;
	char setl[192];
	char cur[64] = "";

	/* startup may have written vtunlan before the vxlan exists */
	if (mesh_uci_get("network.vtunlan", cur, sizeof(cur)) == 0 && cur[0]) {
		/* A peer's br-tun only bridges the vxlan to its APs, so it
		 * needs no address. The trunk peer (portal_detect 5) keeps
		 * dhcp until that mode has been tested. */
		if (ctx->portal_detect == 5) {
			mesh_uci_batch_line("set network.vtunlan.proto='dhcp'");
			/* the default route goes via lan, straight over the mesh */
			mesh_uci_batch_line("set network.vtunlan.defaultroute='0'");
		} else {
			mesh_uci_batch_line("set network.vtunlan.proto='none'");
			mesh_uci_batch_line("delete network.vtunlan.defaultroute");
		}
		/* no prefix from this peer's own ULA on br-tun */
		mesh_uci_batch_line("delete network.vtunlan.ip6assign");
	}

	/* v7: proto dhcp, never none */
	snprintf(setl, sizeof(setl), "set network.%s.proto='dhcp'", net);
	mesh_uci_batch_line(setl);

	mesh_uci_batch_line("set dhcp.@dnsmasq[0].authoritative='0'");
	snprintf(setl, sizeof(setl), "set dhcp.%s.ignore='1'", net);
	mesh_uci_batch_line(setl);
	snprintf(setl, sizeof(setl), "set dhcp.%s.force='0'", net);
	mesh_uci_batch_line(setl);
	snprintf(setl, sizeof(setl), "set dhcp.%s.ra_default='2'", net);
	mesh_uci_batch_line(setl);
	snprintf(setl, sizeof(setl), "set dhcp.%s.dhcpv6='disabled'", net);
	mesh_uci_batch_line(setl);
	snprintf(setl, sizeof(setl), "set dhcp.%s.dhcpv4='disabled'", net);
	mesh_uci_batch_line(setl);
	snprintf(setl, sizeof(setl), "set dhcp.%s.ra='disabled'", net);
	mesh_uci_batch_line(setl);
	snprintf(setl, sizeof(setl), "del_list dhcp.%s.ra_flags='managed-config'", net);
	mesh_uci_batch_line(setl);
	snprintf(setl, sizeof(setl), "del_list dhcp.%s.ra_flags='other-config'", net);
	mesh_uci_batch_line(setl);
	/* del first so a second staging does not add it twice */
	snprintf(setl, sizeof(setl), "del_list dhcp.%s.ra_flags='none'", net);
	mesh_uci_batch_line(setl);
	snprintf(setl, sizeof(setl), "add_list dhcp.%s.ra_flags='none'", net);
	mesh_uci_batch_line(setl);
	mesh_uci_batch_line("set dhcp.@dnsmasq[0].rebind_protection='0'");

	mesh_set_ula_prefix(ctx, "revert");
	/* v7 disables RA; also drop ip6assign so netifd/odhcpd stop holding
	 * and advertising the old portal prefix after reload. */
	snprintf(setl, sizeof(setl), "del network.%s.ip6assign", net);
	mesh_uci_batch_line(setl);
}

/*
 * Remember the role across reboots (portal_detect 1 only), so the next
 * boot can stage it before the startup restart. Committed only when it
 * changes; unset means portal, so a portal never writes it. Mode 4 is
 * always the portal, so a last_role left by mode 1 is ignored there.
 */
static void note_role(struct mesh_ctx *ctx, const char *role)
{
	const char *was = ctx->last_role[0] ? ctx->last_role : "portal";

	if (ctx->portal_detect != 1)
		return;
	/* a confidence test commits nothing; a reboot reverts it */
	if (mesh_auto_config_test_running())
		return;
	if (!strcmp(was, role))
		return;
	if (mesh_uci_commit_option("mesh11sd", "mesh11sd.setup.last_role", role) == 0) {
		snprintf(ctx->last_role, sizeof(ctx->last_role), "%s", role);
		mesh_log_notice(ctx, "Role [ %s ] saved for the next boot", role);
	}
}

int mesh_predicted_peer(struct mesh_ctx *ctx)
{
	return ctx->portal_detect == 1 && !ctx->peer_prediction_off &&
	       !ctx->commit_all && !strcmp(ctx->last_role, "peer");
}

static int wan_has_default_route(const char *dev)
{
	char out[1024];
	char *r4[] = { "ip", "-4", "route", "show", "default", "dev", (char *)dev, NULL };
	char *r6[] = { "ip", "-6", "route", "show", "default", "dev", (char *)dev, NULL };

	if (mesh_run_capture(r4, out, sizeof(out)) == 0 && strstr(out, "default"))
		return 1;
	if (mesh_run_capture(r6, out, sizeof(out)) == 0 && strstr(out, "default"))
		return 1;
	return 0;
}

/*
 * A node that was a peer last time normally boots with peer settings.
 * If its wan already has a default route it is going to be the portal,
 * so start with portal settings instead. The wan lease often lands a few
 * seconds after mesh11sd starts, so wait up to 10 s while the wan link
 * is up. last_role is left as it is, so note_role saves portal later.
 */
void mesh_check_peer_prediction(struct mesh_ctx *ctx)
{
	char wan[64] = "";
	int i;

	if (!mesh_predicted_peer(ctx))
		return;
	if (mesh_uci_get("network.wan.device", wan, sizeof(wan)) != 0 || !wan[0])
		return;
	for (i = 0; i < 10; i++) {
		if (!iface_is_up(wan))
			return;
		if (wan_has_default_route(wan)) {
			ctx->peer_prediction_off = 1;
			mesh_log_notice(ctx,
					"Last role was peer, but wan [ %s ] has a default route - starting with portal settings",
					wan);
			return;
		}
		sleep(1);
	}
}

static void peer_handoff(struct mesh_ctx *ctx)
{
	char key[96], proto[32] = "";
	char path[128];
	FILE *f;
	int staged;

	mesh_log_debug(ctx, "This meshnode is NOT a portal");

	/* Already up as a peer from boot (last_role): leave netifd's dhcp
	 * client, the default route and the vxlan alone. */
	snprintf(key, sizeof(key), "network.%s.proto", ctx->auto_mesh_network);
	mesh_uci_get(key, proto, sizeof(proto));
	staged = !strcmp(proto, "dhcp") && mesh_predicted_peer(ctx);

	if (!staged) {
		snprintf(path, sizeof(path), "/var/run/udhcpc-%s.pid", ctx->device);
		if ((f = fopen(path, "r"))) {
			int pid = 0;
			if (fscanf(f, "%d", &pid) == 1 && pid > 0)
				kill(pid, SIGTERM);
			fclose(f);
		}
		{
			char *argv[] = { "ip", "route", "flush", "default", NULL };
			mesh_run_capture(argv, NULL, 0);
		}
		/* v7: if vxlan is up, tear it down on peer flip */
		{
			char vxname[32], out[128];
			char *show[] = { "ip", "link", "show", vxname, NULL };
			snprintf(vxname, sizeof(vxname), "vxlan%s",
				 ctx->tun_id[0] ? ctx->tun_id : "69");
			if (mesh_run_capture(show, out, sizeof(out)) == 0) {
				char *d[] = { "ip", "link", "set", vxname, "down", NULL };
				char *x[] = { "ip", "link", "del", vxname, NULL };
				mesh_run_capture(d, NULL, 0);
				mesh_run_capture(x, NULL, 0);
			}
		}
	}

	mesh_peer_stage_uci(ctx);

	if (!ctx->portal_ula[0])
		mesh_get_portal_ula(ctx, "get");

	/* Forget our own portal ULA so the next get discovers the real portal
	 * instead of pinging a leftover ::1 on this node. */
	unlink(MESH11SD_TMPDIR "/active_portal");
	ctx->portal_ula[0] = '\0';
	ctx->link_to_portal = 1;
	mesh_network_reload_if_changed(ctx, "peer handoff");
	service_cmd("dnsmasq", "restart");
	service_cmd("odhcpd", "restart");
	service_cmd("system", "restart");
	{
		char sysf[160];
		snprintf(sysf, sizeof(sysf), "/proc/sys/net/ipv6/conf/%s/accept_ra", ctx->device);
		f = fopen(sysf, "w");
		if (f) { fputs("2\n", f); fclose(f); }
	}
	mesh_get_mesh_iflist(ctx);
	ctx->failcount = 0;
	ctx->network_restart = 0;
	/* Just become a peer, so stop opennds */
	mesh_manage_opennds(ctx, "stop");
	note_role(ctx, "peer");
}

static void portal_handoff(struct mesh_ctx *ctx)
{
	char setl[192];
	char path[128];
	char vxname[32];
	char out[128];
	FILE *f;
	int vxlan_up = 0;
	int vxlan_pending = 1;

	mesh_param_set("mesh_connected_to_as", "1");
	snprintf(path, sizeof(path), "/var/run/udhcpc-%s.pid", ctx->device);
	if ((f = fopen(path, "r"))) {
		int pid = 0;
		if (fscanf(f, "%d", &pid) == 1 && pid > 0)
			kill(pid, SIGTERM);
		fclose(f);
	}

	mesh_log_debug(ctx, "This meshnode is an upstream portal");
	snprintf(vxname, sizeof(vxname), "vxlan%s",
		 ctx->tun_id[0] ? ctx->tun_id : "69");
	{
		char *show[] = { "ip", "link", "show", vxname, NULL };
		vxlan_up = (mesh_run_capture(show, out, sizeof(out)) == 0);
		vxlan_pending = !vxlan_up;
	}
	/* startup writes vtunlan before its network restart, so a missing
	 * vxlan no longer means check_vtunnel will restart the network */
	{
		char cur[64] = "";
		if (mesh_uci_get("network.vtunlan", cur, sizeof(cur)) == 0 && cur[0])
			vxlan_pending = 0;
	}
	if (vxlan_up || !vxlan_pending) {
		mesh_uci_batch_line("set network.vtunlan.proto='static'");
		mesh_uci_batch_line("delete network.vtunlan.defaultroute");
		mesh_uci_batch_line("set network.vtunlan.ip6assign='64'");
	}

	snprintf(setl, sizeof(setl), "set network.%s.proto='static'", ctx->auto_mesh_network);
	mesh_uci_batch_line(setl);
	mesh_set_ula_prefix(ctx, "set");
	/* Portal IPv4 into UCI before netifd reload (v7 sets in autostartup;
	 * handoff must not leave a stale address for restore_ipv4 to stack). */
	if (ctx->portal_detect != 5)
		mesh_apply_portal_ipv4(ctx);
	/* v7: if vxlan is about to be created, check_vtunnel will network restart */
	if (!ctx->vtun_enable || !vxlan_pending)
		mesh_network_reload_if_changed(ctx, "portal handoff");

	if (!ctx->portal_ula[0])
		mesh_get_portal_ula(ctx, "get");

	mesh_uci_batch_line("set dhcp.@dnsmasq[0].authoritative='1'");
	mesh_uci_batch_line("set dhcp.@dnsmasq[0].logfacility='-'");
	mesh_uci_batch_line("set dhcp.@dnsmasq[0].quietdhcp='1'");
	{
		char cfgip[64] = "";
		char key[96];
		snprintf(key, sizeof(key), "network.%s.ipaddr", ctx->auto_mesh_network);
		if (mesh_uci_get(key, cfgip, sizeof(cfgip)) == 0 && cfgip[0]) {
			snprintf(setl, sizeof(setl),
				 "del_list dhcp.@dnsmasq[0].server='%s'", cfgip);
			mesh_uci_batch_line(setl);
		}
	}
	snprintf(setl, sizeof(setl), "set dhcp.%s.ignore='0'", ctx->auto_mesh_network);
	mesh_uci_batch_line(setl);
	/* OpenWrt dnsmasq init runs udhcpc dhcp_check on the bridge; another
	 * portal's DHCP offer makes it refuse the lan range unless force=1.
	 * v7 sets authoritative=1 (multi-server NAK) but not force; without force
	 * a dnsmasq restart while a second portal is visible drops lan DHCP.
	 * ARP pin (mesh_ARP) only drops foreign gateway ARP — not UDP 67/68. */
	snprintf(setl, sizeof(setl), "set dhcp.%s.force='1'", ctx->auto_mesh_network);
	mesh_uci_batch_line(setl);
	snprintf(setl, sizeof(setl), "set dhcp.%s.ra_default='2'", ctx->auto_mesh_network);
	mesh_uci_batch_line(setl);
	snprintf(setl, sizeof(setl), "set dhcp.%s.dhcpv6='server'", ctx->auto_mesh_network);
	mesh_uci_batch_line(setl);
	snprintf(setl, sizeof(setl), "set dhcp.%s.dhcpv4='server'", ctx->auto_mesh_network);
	mesh_uci_batch_line(setl);
	snprintf(setl, sizeof(setl), "set dhcp.%s.ra='server'", ctx->auto_mesh_network);
	mesh_uci_batch_line(setl);
	snprintf(setl, sizeof(setl), "del_list dhcp.%s.ra_flags='none'", ctx->auto_mesh_network);
	mesh_uci_batch_line(setl);
	snprintf(setl, sizeof(setl),
		 "del_list dhcp.%s.ra_flags='managed-config'", ctx->auto_mesh_network);
	mesh_uci_batch_line(setl);
	snprintf(setl, sizeof(setl),
		 "del_list dhcp.%s.ra_flags='other-config'", ctx->auto_mesh_network);
	mesh_uci_batch_line(setl);
	snprintf(setl, sizeof(setl),
		 "add_list dhcp.%s.ra_flags='managed-config'", ctx->auto_mesh_network);
	mesh_uci_batch_line(setl);
	snprintf(setl, sizeof(setl),
		 "add_list dhcp.%s.ra_flags='other-config'", ctx->auto_mesh_network);
	mesh_uci_batch_line(setl);
	mesh_uci_batch_line("set dhcp.@dnsmasq[0].rebind_protection='1'");

	/* v7: enable vtunlan DHCP when vxlan is already up */
	if (vxlan_up) {
		mesh_uci_batch_line("set dhcp.vtunlan.dhcpv4='server'");
		mesh_uci_batch_line("set dhcp.vtunlan.dhcpv6='server'");
		mesh_uci_batch_line("set dhcp.vtunlan.ra='server'");
		mesh_uci_batch_line("set dhcp.vtunlan.ignore='0'");
		mesh_uci_batch_line("set dhcp.vtunlan.force='1'");
		mesh_uci_batch_line("del_list dhcp.vtunlan.ra_flags='none'");
		mesh_uci_batch_line("del_list dhcp.vtunlan.ra_flags='managed-config'");
		mesh_uci_batch_line("del_list dhcp.vtunlan.ra_flags='other-config'");
		mesh_uci_batch_line("add_list dhcp.vtunlan.ra_flags='managed-config'");
		mesh_uci_batch_line("add_list dhcp.vtunlan.ra_flags='other-config'");
		mesh_uci_batch_line("set dhcp.@dnsmasq[0].rebind_protection='1'");
	}

	/* v7 restore_ipv4: only if netifd did not put the address on yet */
	if (ctx->portal_detect != 4)
		mesh_restore_ipv4(ctx);

	/* Non-blocking — v7 create_vxlan warns blocking restart hangs on br-lan down */
	mesh_log_debug(ctx, "dnsmasq restarting");
	service_cmd_bg("dnsmasq", "restart");
	service_cmd_bg("odhcpd", "restart");
	service_cmd("system", "restart");
	{
		char sysf[160];
		snprintf(sysf, sizeof(sysf), "/proc/sys/net/ipv6/conf/%s/accept_ra", ctx->device);
		f = fopen(sysf, "w");
		if (f) { fputs("0\n", f); fclose(f); }
	}
	if (ctx->daemon_startup)
		ctx->daemon_startup = 0;
	/* Just become a portal, so start opennds */
	if (ctx->portal_detect != 4)
		mesh_manage_opennds(ctx, "start");
	note_role(ctx, "portal");
}



/* Re-apply the role overlay after the uncommitted changes were dropped
 * (managed.c). */
void mesh_peer_reapply(struct mesh_ctx *ctx)
{
	snprintf(ctx->last_state, sizeof(ctx->last_state), "peer");
	peer_handoff(ctx);
}

void mesh_portal_reapply(struct mesh_ctx *ctx)
{
	snprintf(ctx->last_state, sizeof(ctx->last_state), "portal");
	portal_handoff(ctx);
}

/* Ensure portal dhcp sections have force=1 so OpenWrt dnsmasq init does not
 * drop ranges when another portal answers the udhcpc dhcp_check probe.
 * Idempotent; restarts dnsmasq once if UCI changed (heals pre-alpha20 portals). */
int mesh_ensure_portal_dhcp_force(struct mesh_ctx *ctx)
{
	char cur[16];
	char key[96];
	int changed = 0;

	if (strcmp(ctx->detected_state, "portal") != 0)
		return 0;

	snprintf(key, sizeof(key), "dhcp.%s.force", ctx->auto_mesh_network);
	if (mesh_uci_get(key, cur, sizeof(cur)) != 0 || atoi(cur) != 1) {
		mesh_uci_set(key, "1");
		changed = 1;
	}
	if (ctx->vtun_enable) {
		char vxname[32];
		char out[64];
		char *show[] = { "ip", "link", "show", vxname, NULL };
		int vxlan_up;

		snprintf(vxname, sizeof(vxname), "vxlan%s",
			 ctx->tun_id[0] ? ctx->tun_id : "69");
		show[3] = vxname;
		vxlan_up = (mesh_run_capture(show, out, sizeof(out)) == 0);
		if (vxlan_up) {
			if (mesh_uci_get("dhcp.vtunlan.force", cur, sizeof(cur)) != 0 ||
			    atoi(cur) != 1) {
				mesh_uci_set("dhcp.vtunlan.force", "1");
				changed = 1;
			}
		}
	}
	if (changed) {
		mesh_log_notice(ctx,
				"dhcp force=1 on portal (defeat dnsmasq dhcp_check vs other portals)");
		service_cmd_bg("dnsmasq", "restart");
	}
	return changed;
}

/* Restart dnsmasq once on a portal, after vtunlan has its IPv4 address
 * and the vxlan has joined the tunnel bridge.
 *
 * If dnsmasq starts at boot before vtunlan is up, OpenWrt's init script
 * leaves the vtunlan dhcp-range out.  Later reloads only send SIGHUP,
 * which does not add a new range to a running dnsmasq, so tunnel clients
 * get no lease.  One restart at this point fixes that and writes nothing
 * to flash. */
int mesh_ensure_portal_vtun_dnsmasq(struct mesh_ctx *ctx)
{
	static int done;
	const char *id = ctx->tun_id[0] ? ctx->tun_id : "69";
	char brname[32];
	char path[96];
	char out[256];
	char *show[] = { "ip", "-4", "-o", "addr", "show", "dev", brname, NULL };

	if (!ctx->vtun_enable || strcmp(ctx->detected_state, "portal") != 0) {
		done = 0;
		return 0;
	}
	if (done)
		return 0;

	snprintf(brname, sizeof(brname), "br-tun%s", id);
	snprintf(path, sizeof(path), "/sys/class/net/%s/brif/vxlan%s", brname, id);
	if (access(path, F_OK) != 0)
		return 0;
	out[0] = '\0';
	if (mesh_run_capture(show, out, sizeof(out)) != 0 || !strstr(out, "inet "))
		return 0;

	mesh_log_notice(ctx, "vtunlan is up on %s, restarting dnsmasq once", brname);
	service_cmd_bg("dnsmasq", "restart");
	done = 1;
	return 1;
}

/*
 * v7 mbp_dhcp_lan_defaults, staged. An MBP (portal_detect 4) is a DHCP
 * client on the existing router's lan and serves nothing there except a
 * low preference RA for the mesh ULA /64, so the peers can find it. The
 * router stays the default gateway.
 */
void mesh_mbp_stage_lan(struct mesh_ctx *ctx)
{
	const char *net = ctx->auto_mesh_network;
	char setl[192];

	if (ctx->portal_detect != 4)
		return;
	mesh_set_ula_prefix(ctx, "set");

	stage("set dhcp.%s.dhcpv4='disabled'", net);
	stage("set dhcp.%s.dhcpv6='disabled'", net);
	stage("set dhcp.%s.ignore='1'", net);
	stage("set dhcp.%s.force='0'", net);
	stage("set dhcp.%s.ra='server'", net);
	/* not a default router */
	stage("set dhcp.%s.ra_default='0'", net);
	stage("set dhcp.%s.ra_preference='low'", net);
	stage("set dhcp.%s.ra_slaac='1'", net);
	if (ctx->ula_base[0] && ctx->ula_subnet[0]) {
		snprintf(setl, sizeof(setl),
			 "set dhcp.%s.prefix_filter='%s:%s::/64'",
			 net, ctx->ula_base, ctx->ula_subnet);
		mesh_uci_batch_line(setl);
	}
	/* stateless SLAAC only */
	stage("del_list dhcp.%s.ra_flags='managed-config'", net);
	stage("del_list dhcp.%s.ra_flags='other-config'", net);
	stage("del_list dhcp.%s.ra_flags='none'", net);
	stage("add_list dhcp.%s.ra_flags='other-config'", net);

	stage("set network.%s.proto='dhcp'", net);
	stage("set network.%s.defaultroute='1'", net);
	stage("set network.%s.peerdns='1'", net);
}

/* v7 forced portal block for an MBP, once per run (v7 ~10439). */
int mesh_mbp_conf(struct mesh_ctx *ctx)
{
	static int done;
	char key[96], proto[32] = "";

	if (ctx->portal_detect != 4 || ctx->commit_all || done)
		return 0;

	mesh_log_notice(ctx, "Portal detection is disabled, forcing portal mode (MBP)");
	mesh_param_set("mesh_connected_to_as", "1");

	/* v7 stops udhcpc on the mesh bridge. With lan on proto dhcp that
	 * udhcpc is netifd's client on the router, so only stop a leftover. */
	snprintf(key, sizeof(key), "network.%s.proto", ctx->auto_mesh_network);
	mesh_uci_get(key, proto, sizeof(proto));
	if (strcmp(proto, "dhcp") != 0)
		stop_bridge_udhcpc(ctx);

	mesh_mbp_stage_lan(ctx);
	mesh_uci_batch_line("set dhcp.@dnsmasq[0].authoritative='1'");
	mesh_uci_batch_line("set dhcp.@dnsmasq[0].logfacility='-'");
	mesh_uci_batch_line("set dhcp.@dnsmasq[0].quietdhcp='1'");

	/* the trunk is L2: no DHCP or RA from this node on vtunlan */
	{
		char cur[64] = "";
		if (mesh_uci_get("dhcp.vtunlan", cur, sizeof(cur)) == 0 && cur[0]) {
			mesh_uci_batch_line("set dhcp.vtunlan.dhcpv4='disabled'");
			mesh_uci_batch_line("set dhcp.vtunlan.dhcpv6='disabled'");
			mesh_uci_batch_line("set dhcp.vtunlan.ra='disabled'");
			mesh_uci_batch_line("set dhcp.vtunlan.ignore='1'");
			mesh_uci_batch_line("set dhcp.vtunlan.force='0'");
			mesh_uci_batch_line("del_list dhcp.vtunlan.ra_flags='managed-config'");
			mesh_uci_batch_line("del_list dhcp.vtunlan.ra_flags='other-config'");
			mesh_uci_batch_line("del_list dhcp.vtunlan.ra_flags='none'");
			mesh_uci_batch_line("add_list dhcp.vtunlan.ra_flags='none'");
			mesh_uci_batch_line("delete dhcp.vtunlan.ra_dns");
			mesh_uci_batch_line("set dhcp.@dnsmasq[0].rebind_protection='0'");
		}
	}

	mesh_network_reload_if_changed(ctx, "MBP");
	service_cmd_bg("dnsmasq", "restart");
	service_cmd_bg("odhcpd", "restart");
	done = 1;
	return 1;
}

/* Say why a mode 1 node is becoming a peer, so a wrong flip can be traced. */
static void log_peer_reason(struct mesh_ctx *ctx)
{
	char wan[64] = "";

	if (ctx->portal_detect != 1)
		return;
	if (mesh_uci_get("network.wan.device", wan, sizeof(wan)) != 0 || !wan[0]) {
		mesh_log_notice(ctx, "Becoming a peer: no wan device configured");
		return;
	}
	mesh_log_notice(ctx,
			"Becoming a peer: no upstream gateway on wan [ %s ] (link %s, default route %s)",
			wan, iface_is_up(wan) ? "up" : "down",
			wan_has_default_route(wan) ? "yes" : "no");
}

int mesh_check_portal(struct mesh_ctx *ctx)
{
	mesh_log_debug(ctx, "Checking portal status");
	ctx->is_portal[0] = '\0';

	if (ctx->portal_detect == 2)
		return 0;

	mesh_get_portal_state(ctx);

	if (ctx->portal_detect == 3) {
		/* CPE: always a peer; v7 runs the portal watchdog for it */
		mesh_portal_watchdog(ctx);
		return 0;
	}
	if (ctx->portal_detect == 5) {
		/* TPE special-cased earlier in v7; peer-like */
		return 0;
	}
	if (ctx->portal_detect == 4) {
		mesh_mbp_conf(ctx);
		return 0;
	}

	if (strcmp(ctx->detected_state, "portal") != 0) {
		mesh_log_debug(ctx, "This IS NOT a layer 3 mesh portal");
		if (!strcmp(ctx->detected_state, "peer") && !strcmp(ctx->last_state, "initial"))
			snprintf(ctx->last_state, sizeof(ctx->last_state), "portal");
		if (!strcmp(ctx->detected_state, "peer") && !strcmp(ctx->last_state, "portal")) {
			log_peer_reason(ctx);
			snprintf(ctx->last_state, sizeof(ctx->last_state), "peer");
			peer_handoff(ctx);
		}
	} else {
		mesh_log_debug(ctx, "This IS a layer 3 mesh portal");
		if (!strcmp(ctx->detected_state, "portal") && !strcmp(ctx->last_state, "initial"))
			snprintf(ctx->last_state, sizeof(ctx->last_state), "peer");
		if (!strcmp(ctx->detected_state, "portal") && !strcmp(ctx->last_state, "peer")) {
			snprintf(ctx->last_state, sizeof(ctx->last_state), "portal");
			portal_handoff(ctx);
		}
	}
	mesh_portal_watchdog(ctx);
	write_is_portal(ctx);
	return 0;
}

int mesh_portal_watchdog(struct mesh_ctx *ctx)
{
	int auto_detect = (ctx->portal_detect == 1 || ctx->portal_detect == 3);

	/* portal_detect_threshold 0 turns the watchdog off: no network
	 * restart, reboot or stop because a portal is missing. */
	if (ctx->portal_detect_threshold <= 0) {
		ctx->failcount = 0;
		ctx->network_restart = 0;
		return 0;
	}

	if (strcmp(ctx->detected_state, "portal") != 0 && auto_detect) {
		if (ctx->portal_detect_threshold > ctx->failcount) {
			mesh_log_debug(ctx, "Portal Watchdog countdown [ %d ] ",
				       ctx->portal_detect_threshold - ctx->failcount);
			ctx->failcount++;
			return 0;
		}
		mesh_log_debug(ctx, "Portal Watchdog - checking status ....");
		mesh_watchdog_log(ctx);
		mesh_get_portal_ula(ctx, "discover");
		mesh_log_debug(ctx, "Portal Watchdog probe link_to_portal [ %d ] portal_ula [ %s ]",
			       ctx->link_to_portal, ctx->portal_ula);
		mesh_watchdog_log(ctx);
		if (ctx->link_to_portal == 0) {
			mesh_log_debug(ctx, "Portal Watchdog - portal detected ....");
			mesh_watchdog_log(ctx);
			ctx->failcount = 0;
			ctx->network_restart = 0;
			snprintf(ctx->is_portal, sizeof(ctx->is_portal), "detected");
			snprintf(ctx->detected_state, sizeof(ctx->detected_state), "peer");
			write_is_portal(ctx);
			return 0;
		}
		if (ctx->network_restart == 0) {
			mesh_log_debug(ctx, "Link to portal fail, attempting to (re)establish, iteration [ %d ]",
				       ctx->failcount);
			ctx->failcount = 0;
			ctx->network_restart = 1;
			return 0;
		}
		if (ctx->network_restart == 1) {
			mesh_write_to_syslog(ctx, "err",
				"portal detect threshold reached, watchdog is monitoring");
			mesh_watchdog_log(ctx);
			ctx->network_restart = 2;
			ctx->failcount = 0;
			return 0;
		}
		if (ctx->network_restart == 2) {
			mesh_write_to_syslog(ctx, "notice",
				"portal detect threshold exceeded, watchdog is restarting the network...");
			mesh_watchdog_log(ctx);
			ctx->network_restart = 3;
			service_cmd("network", "restart");
			mesh_set_bridge_mac_addresses(ctx);
			ctx->failcount = 0;
			return 0;
		}
		if (ctx->network_restart == 3) {
			if (ctx->stop_on_error) {
				mesh_write_to_syslog(ctx, "err",
					"portal detect threshold exceeded... disabling mesh management");
				mesh_watchdog_log(ctx);
				ctx->enabled = 0;
			} else if (ctx->reboot_on_error) {
				mesh_write_to_syslog(ctx, "err",
					"portal detect threshold exceeded... rebooting node");
				mesh_watchdog_log(ctx);
				{
					char *argv[] = { "reboot", NULL };
					mesh_run_capture(argv, NULL, 0);
				}
			} else {
				ctx->failcount = 0;
				ctx->network_restart = 0;
			}
		}
	} else {
		ctx->failcount = 0;
		ctx->network_restart = 0;
	}
	return 0;
}

int mesh_get_portal_type(struct mesh_ctx *ctx)
{
	if (!strcmp(ctx->detected_state, "portal")) {
		snprintf(ctx->portal_type, sizeof(ctx->portal_type),
			 ctx->portal_detect == 4 ? "MBP" : "MRP");
		mesh_log_info(ctx, "Portal [ %s@%s ]", ctx->portal_type, ctx->devicemac);
		return 0;
	}
	mesh_get_portal_ula(ctx, "get");
	if (ctx->link_to_portal > 0) {
		snprintf(ctx->portal_type, sizeof(ctx->portal_type), "UNKNOWN");
		return 1;
	}
	snprintf(ctx->portal_type, sizeof(ctx->portal_type), "MRP");
	return 0;
}

int mesh_get_peers(struct mesh_ctx *ctx)
{
	int i;
	char out[8192];

	ctx->peerlist_count = 0;
	mesh_get_mesh_iflist(ctx);
	for (i = 0; i < ctx->iflist_count; i++) {
		char status[16];
		char *p, *line;

		mesh_wait_for_interface(ctx, ctx->iflist[i], status, sizeof(status));
		if (!strcmp(status, "down"))
			continue;
		if (mesh_get_peer_paths(ctx->iflist[i], out, sizeof(out)) < 0)
			continue;
		/* v7: awk NR>1, first column, plus convert_from_la form */
		p = out;
		while ((line = strsep(&p, "\n")) != NULL) {
			unsigned o[6];
			char peermac[32], from_la[32];
			char *tok;

			while (*line == ' ' || *line == '	')
				line++;
			if (!*line)
				continue;
			tok = line;
			if (sscanf(tok, "%31s", peermac) != 1)
				continue;
			if (sscanf(peermac, "%x:%x:%x:%x:%x:%x",
				   &o[0], &o[1], &o[2], &o[3], &o[4], &o[5]) != 6)
				continue;
			if (ctx->peerlist_count < MESH11SD_MAX_PEERS)
				snprintf(ctx->peerlist[ctx->peerlist_count++],
					 sizeof(ctx->peerlist[0]), "%s", peermac);
			if (mesh_convert_from_la(peermac, from_la, sizeof(from_la)) == 0 &&
			    ctx->peerlist_count < MESH11SD_MAX_PEERS)
				snprintf(ctx->peerlist[ctx->peerlist_count++],
					 sizeof(ctx->peerlist[0]), "%s", from_la);
		}
	}
	return 0;
}

static int mesh_ndp_scan_peer(struct mesh_ctx *ctx)
{
	/* v7 ndp_scan_peer: ping ff02::2%br-<zone> to solicit routers for join */
	char br[64];
	char pingaddr[96];
	char *pargv[] = { "ping", "-c", "2", pingaddr, NULL };

	snprintf(br, sizeof(br), "br-%s", ctx->auto_mesh_network);
	snprintf(pingaddr, sizeof(pingaddr), "ff02::2%%%s", br);
	mesh_run_capture(pargv, NULL, 0);
	return 0;
}

int mesh_ccpy_setup(struct mesh_ctx *ctx)
{
	char show[4096];
	char *p, *line;
	char connectlist_path[128];
	FILE *cf;

	mesh_get_peers(ctx);
	mesh_ndp_scan_peer(ctx);

	snprintf(connectlist_path, sizeof(connectlist_path),
		 "%s/connectlist", MESH11SD_TMPDIR);
	cf = fopen(connectlist_path, "w");
	if (mesh_uci_show_filter("wireless", "mode='mesh'", show, sizeof(show)) != 0) {
		if (cf)
			fclose(cf);
		return 0;
	}
	p = show;
	while ((line = strsep(&p, " \n")) != NULL) {
		char sect[96], *eq, netkey[96], net[64], devkey[96], br[64];
		char out[4096];
		char *argv[] = { "ip", "-6", "neigh", NULL };
		char *np, *nline;

		/* line is "wireless.<section>.mode='mesh'"; keep "wireless.<section>" */
		eq = strstr(line, ".mode=");
		if (!eq)
			continue;
		snprintf(sect, sizeof(sect), "%s", line);
		sect[eq - line] = '\0';
		snprintf(netkey, sizeof(netkey), "%s.network", sect);
		if (mesh_uci_get(netkey, net, sizeof(net)) != 0)
			continue;
		/* The key needs its own buffer: mesh_uci_get clears the output first. */
		snprintf(devkey, sizeof(devkey), "network.%s.device", net);
		if (mesh_uci_get(devkey, br, sizeof(br)) != 0 || !br[0])
			snprintf(br, sizeof(br), "br-%s", net);
		if (mesh_run_capture(argv, out, sizeof(out)) == 0) {
			np = out;
			while ((nline = strsep(&np, "\n")) != NULL) {
				char addr[96], iface[64], lladdr[8], mac[32];
				if (!strstr(nline, "fe80::") || !strstr(nline, "lladdr"))
					continue;
				if (sscanf(nline, "%95s dev %63s %7s %31s",
					   addr, iface, lladdr, mac) >= 4) {
					if (strcmp(iface, br) != 0 &&
					    strcmp(iface, net) != 0)
						continue;
					if (cf)
						fprintf(cf, "%s%%%s,%s\n", addr, iface, mac);
				}
			}
		}
		break; /* first mesh network only, as v7 */
	}
	if (cf)
		fclose(cf);
	return 0;
}

int mesh_check_odhcpd(struct mesh_ctx *ctx)
{
	/* v7 check_odhcpd: delay one checkinterval after portal so ULA is on
	 * lan before odhcpd restart (immediate restart races set_ula/netifd). */
	static int odhcpd_check;
	char lan_ra[32] = "";
	char vtun_ignore[32] = "";
	char key[96];
	int need_ra = 0;

	if (strcmp(ctx->detected_state, "portal") != 0) {
		odhcpd_check = 0;
		return 0;
	}
	snprintf(key, sizeof(key), "dhcp.%s.ra", ctx->auto_mesh_network);
	mesh_uci_get(key, lan_ra, sizeof(lan_ra));
	mesh_uci_get("dhcp.vtunlan.ignore", vtun_ignore, sizeof(vtun_ignore));
	if (!strcmp(lan_ra, "server"))
		need_ra = 1;
	if (!strcmp(vtun_ignore, "0"))
		need_ra = 1;
	if (!need_ra)
		return 0;
	if (odhcpd_check == 0) {
		odhcpd_check = 1;
	} else if (odhcpd_check == 1) {
		mesh_log_debug(ctx, "odhcpd restarting");
		service_cmd("odhcpd", "restart");
		odhcpd_check = 2;
	}
	return 0;
}

/* v7 manage_fallback_ula_route: ensure mesh11sd-owned ULAs on bridges.
 * Each bridge gets:
 *   1) prefix:ip6hint::1  (portal gateway ULA; portal add / peer delete)
 *   2) prefix:ip6hint:EUI64 from bridge MAC (deterministic; portal_detect!=4)
 * Do NOT touch kernel_ra / RA-derived addresses — only mesh11sd-owned ::1
 * and EUI-64 IIDs (and stale ones with wrong subnet).
 */
/* Compare parsed addresses, not text: ip compresses fda3:01d5:... to
 * fda3:1d5:..., so a strstr for the form we would add never matches and
 * the address is added again every pass.
 */
static int ipv6_addr_present(const char *dev, const char *addr_with_pfx)
{
	char out[4096];
	char want_txt[128];
	char *slash, *end, *line, *save, *p;
	unsigned want_pfx = 128, have_pfx;
	struct in6_addr want, have;
	char *argv[] = { "ip", "-6", "addr", "show", "dev", (char *)dev, NULL };

	if (!addr_with_pfx || !addr_with_pfx[0])
		return 0;
	snprintf(want_txt, sizeof(want_txt), "%s", addr_with_pfx);
	slash = strchr(want_txt, '/');
	if (slash) {
		*slash = '\0';
		want_pfx = (unsigned)strtoul(slash + 1, &end, 10);
		if (end == slash + 1)
			want_pfx = 128;
	}
	if (inet_pton(AF_INET6, want_txt, &want) != 1)
		return 0;
	if (mesh_run_capture(argv, out, sizeof(out)) != 0)
		return 0;

	for (line = strtok_r(out, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
		p = strstr(line, "inet6 ");
		if (!p)
			continue;
		p += 6;
		while (*p == ' ')
			p++;
		slash = strchr(p, '/');
		if (!slash)
			continue;
		*slash = '\0';
		if (inet_pton(AF_INET6, p, &have) != 1)
			continue;
		have_pfx = (unsigned)strtoul(slash + 1, &end, 10);
		if (end != slash + 1 && have_pfx == want_pfx &&
		    memcmp(&want, &have, sizeof(want)) == 0)
			return 1;
	}
	return 0;
}

static int ipv6_addr_add(const char *dev, const char *addr_with_pfx)
{
	char *argv[] = {
		"ip", "-6", "addr", "add", (char *)addr_with_pfx, "dev",
		(char *)dev, NULL
	};
	return mesh_run_capture(argv, NULL, 0);
}

static int ipv6_addr_del(const char *dev, const char *addr_with_pfx)
{
	char *argv[] = {
		"ip", "-6", "addr", "del", (char *)addr_with_pfx, "dev",
		(char *)dev, NULL
	};
	return mesh_run_capture(argv, NULL, 0);
}

/* RFC 4291 EUI-64: xor the U/L bit and insert fffe. v7 connect and the
 * original manage_fallback_ula_route did this; a later v7 edit commented
 * the xor out and v8 copied that, so the portal never got the address
 * the connect web_ui URL uses. */
static int eui64_from_mac(const char *mac, char *out, size_t outlen)
{
	char bare[32];
	char eui[20];
	size_t i, j = 0;
	unsigned first;

	if (!mac || !mac[0])
		return -1;
	for (i = 0; mac[i] && j < sizeof(bare) - 1; i++) {
		if (mac[i] == ':' || mac[i] == '-')
			continue;
		bare[j++] = (char)tolower((unsigned char)mac[i]);
	}
	bare[j] = '\0';
	if (j != 12)
		return -1;
	if (sscanf(bare, "%2x", &first) != 1)
		return -1;
	first ^= 0x02;
	snprintf(eui, sizeof(eui), "%02x%.4sfffe%.6s", first, bare + 2, bare + 6);
	snprintf(out, outlen, "%.4s:%.4s:%.4s:%.4s",
		 eui, eui + 4, eui + 8, eui + 12);
	return 0;
}

static int bridge_mac(const char *dev, char *out, size_t outlen)
{
	char path[128];
	FILE *f;
	char line[64];
	size_t n;

	snprintf(path, sizeof(path), "/sys/class/net/%s/address", dev);
	f = fopen(path, "r");
	if (!f)
		return -1;
	if (!fgets(line, sizeof(line), f)) {
		fclose(f);
		return -1;
	}
	fclose(f);
	n = strcspn(line, "\r\n");
	line[n] = '\0';
	if (n < 11)
		return -1;
	snprintf(out, outlen, "%s", line);
	return 0;
}

/* Ensure ::1 (Part 1) and EUI-64 (Part 2) ULAs for one bridge.
 * portal_ula_1 = "prefix:hint::1" WITHOUT /64 (v7 $portal_ula); may be NULL
 * to skip Part 1. subnet = this bridge's ip6hint for the EUI-64 /64. */
static void ensure_bridge_ulas(struct mesh_ctx *ctx, const char *dev,
			       const char *portal_ula_1, const char *subnet,
			       int is_portal)
{
	char portal_addr[96];
	char eui[40];
	char mac[32];
	char ula_addr[128];

	if (!dev || !dev[0] || !ctx->ula_base[0])
		return;

	/* Part 1: portal ::1 — add on portal, delete on peer if leftover */
	if (portal_ula_1 && portal_ula_1[0]) {
		snprintf(portal_addr, sizeof(portal_addr), "%s/64", portal_ula_1);
		if (is_portal) {
			mesh_log_debug(ctx,
				       "manage_fallback_ula_route - Node is a portal");
			mesh_log_debug(ctx,
				       "portal_ula_addr is [ %s ], checking...",
				       portal_addr);
			if (!ipv6_addr_present(dev, portal_addr)) {
				mesh_log_info(ctx,
					      "Portal mode → adding portal ULA %s to bridge %s",
					      portal_addr, dev);
				if (ipv6_addr_add(dev, portal_addr) == 0)
					mesh_log_notice(ctx,
							"Portal ULA %s added to %s",
							portal_addr, dev);
				else
					mesh_log_err(ctx,
						     "Failed to add portal ULA %s to %s",
						     portal_addr, dev);
			} else {
				mesh_log_debug(ctx,
					       "portal_ula_addr [ %s ] is present",
					       portal_addr);
			}
		} else {
			mesh_log_debug(ctx,
				       "manage_fallback_ula_route - Node is a peer");
			mesh_log_debug(ctx,
				       "portal_ula_addr is [ %s ], checking...",
				       portal_addr);
			if (ipv6_addr_present(dev, portal_addr)) {
				mesh_log_info(ctx,
					      "Peer mode → deleting portal ULA %s from bridge %s",
					      portal_addr, dev);
				if (ipv6_addr_del(dev, portal_addr) == 0)
					mesh_log_notice(ctx,
							"Portal ULA %s deleted from %s",
							portal_addr, dev);
				else
					mesh_log_err(ctx,
						     "Failed to remove portal ULA %s from %s",
						     portal_addr, dev);
			}
		}
	}

	/* Part 2: deterministic EUI-64 ULA (all nodes when portal_detect != 4) */
	if (ctx->portal_detect == 4 || !subnet || !subnet[0])
		return;
	if (bridge_mac(dev, mac, sizeof(mac)) != 0)
		return;
	if (eui64_from_mac(mac, eui, sizeof(eui)) != 0)
		return;
	snprintf(ula_addr, sizeof(ula_addr), "%s:%s:%s/64",
		 ctx->ula_base, subnet, eui);
	if (!ipv6_addr_present(dev, ula_addr)) {
		mesh_log_info(ctx,
			      "Adding deterministic ULA address %s to bridge %s",
			      ula_addr, dev);
		if (ipv6_addr_add(dev, ula_addr) == 0)
			mesh_log_notice(ctx, "ULA address %s added to %s",
					ula_addr, dev);
		else
			mesh_log_err(ctx, "Failed to add ULA address %s to %s",
				     ula_addr, dev);
	}
}

/* Compare IPv6 hextets numerically so "0abc" and "abc" match. */
static int hextet_eq(const char *a, const char *b)
{
	char *ea, *eb;
	unsigned long ia, ib;

	if (!a || !b || !a[0] || !b[0])
		return 0;
	ia = strtoul(a, &ea, 16);
	ib = strtoul(b, &eb, 16);
	if (ea == a || eb == b)
		return 0;
	return ia == ib;
}

static int addr_is_gateway_ula(const char *addr)
{
	size_t n;

	if (!addr)
		return 0;
	n = strlen(addr);
	return n >= 3 && strcmp(addr + n - 3, "::1") == 0;
}

/* Subnets mesh11sd has used this boot (own hints and portal subnets it
 * has added addresses on). Kept in tmpdir so a restart still knows them.
 * Other subnets on the same ULA /48 (e.g. apmond's collector prefix)
 * are left alone. */
#define USED_SUBNETS_MAX 16
#define USED_SUBNETS_FILE MESH11SD_TMPDIR "/used_ula_subnets"

static char used_subnets[USED_SUBNETS_MAX][8];
static int used_subnet_count;
static int used_subnets_loaded;

static int subnet_in_used(const char *sub)
{
	int i;

	if (!sub || !sub[0])
		return 0;
	for (i = 0; i < used_subnet_count; i++)
		if (hextet_eq(used_subnets[i], sub))
			return 1;
	return 0;
}

static void remember_used_subnet(const char *sub)
{
	FILE *f;

	if (!sub || !sub[0] || subnet_in_used(sub))
		return;
	if (used_subnet_count >= USED_SUBNETS_MAX)
		return;
	snprintf(used_subnets[used_subnet_count++], 8, "%s", sub);
	f = fopen(USED_SUBNETS_FILE, "a");
	if (f) {
		fprintf(f, "%s\n", sub);
		fclose(f);
	}
}

static void load_used_subnets(void)
{
	FILE *f;
	char line[16];

	if (used_subnets_loaded)
		return;
	used_subnets_loaded = 1;
	f = fopen(USED_SUBNETS_FILE, "r");
	if (!f)
		return;
	while (used_subnet_count < USED_SUBNETS_MAX && fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		if (line[0] && !subnet_in_used(line))
			snprintf(used_subnets[used_subnet_count++], 8, "%s", line);
	}
	fclose(f);
}

/* 1 if this is a subnet mesh11sd uses or has used: this node's lan or
 * vtun hint, or a portal subnet already remembered. */
static int subnet_used_by_mesh11sd(const char *sub, const char *own_sub,
				  const char *own_vxsub)
{
	if (!sub || !sub[0])
		return 0;
	if (hextet_eq(sub, own_sub) || hextet_eq(sub, own_vxsub))
		return 1;
	return subnet_in_used(sub);
}

/* Remove stale mesh11sd-owned ULAs (wrong-subnet ::1 / EUI64) relative to
 * the current portal. Leaves kernel_ra alone. On a peer, also drop any
 * leftover global ::1 (netifd ip6assign on a reverted ula_prefix). An empty
 * want_subnet means every mesh-owned address on ula_base is stale.
 *
 * mesh11sd only adds a ::1 or EUI-64 on this node's own lan or vtun
 * subnet hint (own_sub, own_vxsub) or on a portal subnet it has used, so
 * an address on any other subnet belongs to something else (e.g. the
 * apmond collector prefix) and is left alone. */
static void cleanup_stale_bridge_ulas(struct mesh_ctx *ctx, const char *dev,
				     const char *want_subnet, int is_portal,
				     const char *own_sub, const char *own_vxsub)
{
	char out[8192];
	char mac[32];
	char eui[40] = "";
	char *argv[] = { "ip", "-6", "addr", "show", "dev", (char *)dev, NULL };
	char *p, *line;
	char prefix_match[64];
	int have_eui;

	if (!dev[0] || !ctx->ula_base[0])
		return;
	have_eui = (bridge_mac(dev, mac, sizeof(mac)) == 0 &&
		    eui64_from_mac(mac, eui, sizeof(eui)) == 0);
	snprintf(prefix_match, sizeof(prefix_match), "inet6 %s:", ctx->ula_base);

	load_used_subnets();
	remember_used_subnet(own_sub);
	remember_used_subnet(own_vxsub);
	remember_used_subnet(want_subnet);

	if (mesh_run_capture(argv, out, sizeof(out)) != 0)
		return;
	p = out;
	while ((line = strsep(&p, "\n")) != NULL) {
		char addr[128];
		char addr_only[128];
		char old_subnet[16] = "";
		char *slash;
		char *tok;
		int is_gw, on_mesh, keep, owned;

		tok = strstr(line, "inet6 ");
		if (!tok)
			continue;
		tok += 6;
		sscanf(tok, "%127s", addr);
		snprintf(addr_only, sizeof(addr_only), "%s", addr);
		slash = strchr(addr_only, '/');
		if (slash)
			*slash = '\0';
		is_gw = addr_is_gateway_ula(addr_only);
		on_mesh = strstr(line, prefix_match) != NULL;

		owned = 0;
		keep = 0;
		if (on_mesh &&
		    mesh_ula_parts_from_addr(addr_only, NULL, 0,
					     old_subnet, sizeof(old_subnet)) == 0) {
			keep = (want_subnet && want_subnet[0] &&
				hextet_eq(old_subnet, want_subnet));
			/* mesh11sd-owned: a portal ::1 or our EUI-64, only
			 * on a subnet mesh11sd uses or has used. */
			if (subnet_used_by_mesh11sd(old_subnet, own_sub,
						    own_vxsub)) {
				if (is_gw)
					owned = 1;
				if (have_eui && eui[0] && strstr(addr_only, eui))
					owned = 1;
			}
		}
		if (owned && !keep) {
			if (ipv6_addr_del(dev, addr) == 0) {
				mesh_log_notice(ctx,
						"Removed stale portal address %s from %s",
						addr, dev);
				mesh_watchdog_log(ctx);
			}
			continue;
		}

		/* Peer leftover: netifd ip6assign ::1 on a different ula_base
		 * (the reverted OpenWrt prefix). Do not touch link-local. */
		if (!is_portal && !on_mesh && is_gw &&
		    strstr(line, "scope global")) {
			if (ipv6_addr_del(dev, addr) == 0) {
				mesh_log_notice(ctx,
						"Removed stale portal address %s from %s",
						addr, dev);
				mesh_watchdog_log(ctx);
			}
		}
	}
}

static void cleanup_stale_onlink_routes(struct mesh_ctx *ctx, const char *dev,
					const char *want_subnet)
{
	char out[8192];
	char *argv[] = {
		"ip", "-6", "route", "show", "dev", (char *)dev,
		"proto", "static", NULL
	};
	char *p, *line;
	char pfx_head[64];

	if (!dev || !dev[0] || !ctx->ula_base[0])
		return;
	snprintf(pfx_head, sizeof(pfx_head), "%s:", ctx->ula_base);
	if (mesh_run_capture(argv, out, sizeof(out)) != 0)
		return;
	p = out;
	while ((line = strsep(&p, "\n")) != NULL) {
		char prefix[96];
		char old_subnet[16];
		char *delv[] = {
			"ip", "-6", "route", "del", prefix, "dev", (char *)dev,
			"onlink", "metric", "512", "proto", "static", NULL
		};

		if (!strstr(line, "metric 512"))
			continue;
		if (sscanf(line, "%95s", prefix) != 1)
			continue;
		if (strncmp(prefix, pfx_head, strlen(pfx_head)) != 0)
			continue;
		if (!strstr(prefix, "::/64"))
			continue;
		if (mesh_ula_parts_from_addr(prefix, NULL, 0,
					     old_subnet, sizeof(old_subnet)) != 0)
			continue;
		if (want_subnet && want_subnet[0] &&
		    hextet_eq(old_subnet, want_subnet))
			continue;
		if (mesh_run_capture(delv, NULL, 0) == 0) {
			mesh_log_notice(ctx, "Removed stale portal route %s from %s",
					prefix, dev);
			mesh_watchdog_log(ctx);
		}
	}
}

static void cleanup_stale_portal_neighs(struct mesh_ctx *ctx, const char *dev,
					const char *want_subnet)
{
	char out[8192];
	char *argv[] = {
		"ip", "-6", "neigh", "show", "dev", (char *)dev, NULL
	};
	char addrs[8192];
	char *addr_argv[] = {
		"ip", "-6", "addr", "show", "dev", (char *)dev, NULL
	};
	char *p, *line;
	char pfx_head[64];

	if (!dev || !dev[0] || !ctx->ula_base[0])
		return;
	snprintf(pfx_head, sizeof(pfx_head), "%s:", ctx->ula_base);
	/* Runs after cleanup_stale_bridge_ulas, so any address still on a
	 * subnet belongs to someone else (e.g. apmond) and its ::1 is live. */
	if (mesh_run_capture(addr_argv, addrs, sizeof(addrs)) != 0)
		addrs[0] = '\0';
	if (mesh_run_capture(argv, out, sizeof(out)) != 0)
		return;
	p = out;
	while ((line = strsep(&p, "\n")) != NULL) {
		char neigh[96];
		char in_use[96];
		char old_subnet[16];
		char *delv[] = {
			"ip", "-6", "neigh", "del", neigh, "dev",
			(char *)dev, NULL
		};

		if (sscanf(line, "%95s", neigh) != 1)
			continue;
		if (!addr_is_gateway_ula(neigh))
			continue;
		if (strncmp(neigh, pfx_head, strlen(pfx_head)) != 0)
			continue;
		if (mesh_ula_parts_from_addr(neigh, NULL, 0,
					     old_subnet, sizeof(old_subnet)) != 0)
			continue;
		if (want_subnet && want_subnet[0] &&
		    hextet_eq(old_subnet, want_subnet))
			continue;
		snprintf(in_use, sizeof(in_use), "inet6 %s:%s:",
			 ctx->ula_base, old_subnet);
		if (strstr(addrs, in_use))
			continue;
		if (mesh_run_capture(delv, NULL, 0) == 0) {
			mesh_log_notice(ctx,
					"Removed stale portal neighbour %s from %s",
					neigh, dev);
			mesh_watchdog_log(ctx);
		}
	}
}

static void ensure_sticky_onlink_route(struct mesh_ctx *ctx, const char *dev,
				      const char *subnet)
{
	char pfx[96];
	char out[4096];
	char *show[] = { "ip", "-6", "route", "show", pfx, NULL };
	char *add[] = {
		"ip", "-6", "route", "add", pfx, "dev", (char *)dev,
		"onlink", "metric", "512", "proto", "static", NULL
	};

	if (!dev[0] || !ctx->ula_base[0] || !subnet[0])
		return;
	snprintf(pfx, sizeof(pfx), "%s:%s::/64", ctx->ula_base, subnet);
	show[4] = pfx;
	add[4] = pfx;
	if (mesh_run_capture(show, out, sizeof(out)) == 0 &&
	    strstr(out, "proto static") && strstr(out, "metric 512") &&
	    strstr(out, "onlink"))
		return;
	mesh_log_info(ctx,
		      "Adding sticky fallback on-link route %s dev %s (peer auto-detect mode)",
		      pfx, dev);
	if (mesh_run_capture(add, NULL, 0) == 0)
		mesh_log_notice(ctx, "Sticky fallback on-link route added on %s",
				dev);
	else
		mesh_log_err(ctx, "Failed to add fallback route on %s", dev);
}

/* ---- L2 loop check: a portal's own prefix seen on another device ---- */

#define LOOP_IFUP_SECS	600	/* restart the wan IPv6 at most this often */

/* The dhcpv6 interface (usually wan6) on device dev, if there is one. */
static int dhcpv6_iface_for_dev(const char *dev, char *iface, size_t len)
{
	char show[8192];
	char *argv[] = { "uci", "-q", "show", "network", NULL };
	char *p, *line;

	if (mesh_run_capture(argv, show, sizeof(show)) != 0)
		return -1;
	p = show;
	while ((line = strsep(&p, "\n")) != NULL) {
		char sect[64], key[96], device[64] = "";
		char *dot = strstr(line, ".proto='dhcpv6'");

		if (strncmp(line, "network.", 8) != 0 || !dot)
			continue;
		snprintf(sect, sizeof(sect), "%.*s", (int)(dot - line - 8), line + 8);
		snprintf(key, sizeof(key), "network.%s.device", sect);
		if (mesh_uci_get(key, device, sizeof(device)) != 0)
			continue;
		if (device[0] == '@') {
			/* alias: wan6 on "@wan" uses wan's device */
			snprintf(key, sizeof(key), "network.%s.device", device + 1);
			if (mesh_uci_get(key, device, sizeof(device)) != 0)
				continue;
		}
		if (!strcmp(device, dev)) {
			snprintf(iface, len, "%s", sect);
			return 0;
		}
	}
	return -1;
}

/*
 * A portal's own lan and vtun prefixes belong on its own bridges only.
 * If a route for one turns up on another device, the portal's own router
 * advertisement has come back to it on that device (normally its wan):
 * the mesh and the upstream network are joined at layer 2. The wan6
 * client then holds routes for the prefix that beat the mesh bridge
 * route, and the mesh can no longer reach the portal ULA.
 *
 * Warn once per occurrence and restart that device's dhcpv6 interface,
 * at most every LOOP_IFUP_SECS. The routes are owned by netifd and the
 * dhcpv6 client, which put deleted routes back from the client's state
 * on its next update, so a restart of the interface is what clears them.
 * If the loop is still there the prefix comes back and is reported again.
 */
static void check_own_prefix_loop(struct mesh_ctx *ctx, int slot,
				  const char *subnet, const char *lan_dev,
				  const char *tun_dev)
{
	static int warned[2];
	static time_t last_ifup;
	char pfx[96], out[2048], dev[32], iface[64];
	char *argv[] = { "ip", "-6", "route", "show", pfx, NULL };
	char *p, *line;
	int found = 0;

	if (!subnet || !subnet[0] || !ctx->ula_base[0])
		return;
	snprintf(pfx, sizeof(pfx), "%s:%s::/64", ctx->ula_base, subnet);
	if (mesh_run_capture(argv, out, sizeof(out)) != 0)
		return;
	p = out;
	while ((line = strsep(&p, "\n")) != NULL) {
		/* "ip -6 route show <prefix>" leaves the prefix out, so a
		 * line can start with "dev" */
		char *d = !strncmp(line, "dev ", 4) ? line : strstr(line, " dev ");

		if (!d || sscanf(strstr(d, "dev ") + 4, "%31s", dev) != 1)
			continue;
		if (!strcmp(dev, "lo") || !strcmp(dev, lan_dev) ||
		    !strcmp(dev, tun_dev))
			continue;
		found = 1;
		break;
	}
	if (!found) {
		warned[slot] = 0;
		return;
	}
	if (!warned[slot]) {
		mesh_log_warn(ctx, "Loop detected: own prefix %s seen on %s - check cabling",
			      pfx, dev);
		mesh_watchdog_log(ctx);
		warned[slot] = 1;
	}
	if (last_ifup && time(NULL) - last_ifup < LOOP_IFUP_SECS)
		return;
	if (dhcpv6_iface_for_dev(dev, iface, sizeof(iface)) != 0)
		return;
	{
		char *ifup[] = { "/sbin/ifup", iface, NULL };

		mesh_log_notice(ctx, "Restarting interface %s to drop own prefix %s from %s",
				iface, pfx, dev);
		mesh_run_capture(ifup, NULL, 0);
		last_ifup = time(NULL);
		/* report it again if it comes back after the restart */
		warned[slot] = 0;
	}
}

int mesh_manage_fallback_ula_route(struct mesh_ctx *ctx)
{
	const char *lan_dev;
	char tun_dev[32];
	int is_portal;
	int got_portal;
	char own_sub[8];
	char own_vxsub[8];

	mesh_refresh_bridgemac(ctx);
	lan_dev = ctx->device[0] ? ctx->device : "";
	if (!lan_dev[0]) {
		mesh_log_warn(ctx,
			      "No %s/devicemac found → cannot determine bridge for ULA/route",
			      MESH11SD_TMPDIR);
		return 1;
	}

	mesh_set_ula_prefix(ctx, "get");
	if (!ctx->ula_prefix[0] || !ctx->ula_base[0]) {
		mesh_log_warn(ctx, "Could not determine ULA prefix for address/route");
		return 1;
	}
	mesh_log_debug(ctx, "ula_base [ %s ]", ctx->ula_base);

	/* This node's own subnet hints, before get_portal_ula overwrites
	 * ula_subnet with the current portal's. */
	snprintf(own_sub, sizeof(own_sub), "%s", ctx->ula_subnet);
	snprintf(own_vxsub, sizeof(own_vxsub), "%s", ctx->ula_vxsubnet);

	got_portal = (mesh_get_portal_ula(ctx, "get") == 0);
	is_portal = (strcmp(ctx->detected_state, "portal") == 0);

	/* A peer's ULA subnet is only the current portal's 4th hextet, never
	 * the local factory-hash hint left by set_ula_prefix get. If no portal
	 * is known yet, do not invent one — just drop leftovers. */
	{
		const char *lan_gw = ctx->portal_ula[0] ? ctx->portal_ula : NULL;
		const char *lan_sub = "";
		const char *rdev = lan_dev;

		if (is_portal)
			lan_sub = ctx->ula_subnet;
		else if (got_portal && ctx->ula_subnet[0])
			lan_sub = ctx->ula_subnet;

		ensure_bridge_ulas(ctx, lan_dev, lan_gw, lan_sub, is_portal);
		/* With no portal known, lan_sub is empty and the cleanup
		 * would treat every mesh subnet as stale. On a peer that
		 * includes the live portal subnet: its own address there,
		 * the on-link route and the portal neighbour ::1 are
		 * removed, so the next probe cannot reach the portal and
		 * the failure keeps repeating after a network bounce.
		 * Leave them until a portal is found again. */
		if (is_portal || (got_portal && lan_sub[0])) {
			cleanup_stale_bridge_ulas(ctx, lan_dev, lan_sub, is_portal,
						  own_sub, own_vxsub);
			cleanup_stale_onlink_routes(ctx, lan_dev, lan_sub);
			cleanup_stale_portal_neighs(ctx, lan_dev, lan_sub);
		}

		if (ctx->portal_detect == 3)
			rdev = "br-wan";
		if (lan_sub[0])
			ensure_sticky_onlink_route(ctx, rdev, lan_sub);
	}

	/* A portal (not an MBP or TPE, whose lan is the router's) checks
	 * that its own prefixes have not come back to it on its wan. */
	if (is_portal && ctx->portal_detect != 4 && ctx->portal_detect != 5) {
		char tun[32];

		snprintf(tun, sizeof(tun), "br-tun%s",
			 ctx->tun_id[0] ? ctx->tun_id : "69");
		check_own_prefix_loop(ctx, 0, own_sub, lan_dev, tun);
		if (ctx->vtun_enable)
			check_own_prefix_loop(ctx, 1, own_vxsub, lan_dev, tun);
	}

	/* br-tun: same two ULAs using vtunlan ip6hint (ula_vxsubnet) */
	if (ctx->vtun_enable && ctx->tun_id[0] && ctx->ula_vxsubnet[0]) {
		char syspath[64];
		char vtun_gw[96];
		const char *tun_sub;

		snprintf(tun_dev, sizeof(tun_dev), "br-tun%s", ctx->tun_id);
		snprintf(syspath, sizeof(syspath), "/sys/class/net/%s", tun_dev);
		snprintf(vtun_gw, sizeof(vtun_gw), "%s:%s::1",
			 ctx->ula_base, ctx->ula_vxsubnet);
		/* The vxlan subnet is this node's own hint, so only a portal
		 * serves it. A peer's br-tun is bridged to the portal's, so
		 * it must not carry its own subnet: drop any mesh-owned ULA. */
		tun_sub = is_portal ? ctx->ula_vxsubnet : "";

		if (access(syspath, F_OK) == 0) {
			if (is_portal)
				ensure_bridge_ulas(ctx, tun_dev, vtun_gw,
						   ctx->ula_vxsubnet, is_portal);
			cleanup_stale_bridge_ulas(ctx, tun_dev, tun_sub,
						  is_portal, own_sub,
						  own_vxsub);
			cleanup_stale_onlink_routes(ctx, tun_dev, tun_sub);
			cleanup_stale_portal_neighs(ctx, tun_dev, tun_sub);
		}
	}

	return got_portal || is_portal ? 0 : 1;
}

/*
 * v7 per-pass accept_ra check on the mesh bridge. A netifd reload puts it
 * back to the kernel default, which is 0 on a forwarding node, and then a
 * peer gets no SLAAC addresses and cannot reach the portal ULA.
 * Portal (not MBP): 0. MBP and peers: 2.
 */
void mesh_check_accept_ra(struct mesh_ctx *ctx)
{
	char sysf[160], cur[8] = "";
	const char *want;
	FILE *f;

	if (!ctx->device[0])
		return;
	if (ctx->portal_detect == 4 || !strcmp(ctx->detected_state, "peer"))
		want = "2";
	else if (!strcmp(ctx->detected_state, "portal"))
		want = "0";
	else
		return;

	snprintf(sysf, sizeof(sysf), "/proc/sys/net/ipv6/conf/%s/accept_ra", ctx->device);
	f = fopen(sysf, "r");
	if (!f)
		return;
	if (!fgets(cur, sizeof(cur), f))
		cur[0] = '\0';
	fclose(f);
	cur[strcspn(cur, "\n")] = '\0';
	if (!strcmp(cur, want))
		return;

	f = fopen(sysf, "w");
	if (!f)
		return;
	fprintf(f, "%s\n", want);
	fclose(f);
	mesh_log_debug(ctx, "accept_ra on [ %s ] set to [ %s ]", ctx->device, want);
}
