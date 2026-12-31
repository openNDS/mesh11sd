/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef MESH11SD_H
#define MESH11SD_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifndef MESH11SD_VERSION
#define MESH11SD_VERSION "8.0.0_beta1"
#endif

#define MESH11SD_TMPDIR "/tmp/mesh11sd"
#define MESH11SD_PARAMS_FILE MESH11SD_TMPDIR "/mesh_params"
/* Written by "mesh11sd config_reload", removed by the daemon when it reloads */
#define MESH11SD_RELOAD_FLAG MESH11SD_TMPDIR "/config_reload"
#define MESH11SD_AUTO_CONFIG_TEST_FLAG MESH11SD_TMPDIR "/auto_config_test"
#define MESH11SD_RUNNING_SETUP MESH11SD_TMPDIR "/running_setup"
#define MESH11SD_CONFIG "mesh11sd"
#define MESH11SD_LOG_NAME "mesh11sd_log.log"
#define MESH11SD_MAX_IFACES 16
#define MESH11SD_MAX_RADIOS 8
#define MESH11SD_MAX_PEERS 128
#define MESH11SD_MAX_PATH_ULAS 64

/* A mesh path destination whose node ULA is known (connectlist + mpp dump). */
struct mesh_path_ula {
	char mesh_mac[32];	/* mpath dest / label mac */
	char node_mac[32];	/* bridge / ndpmac */
	char node_ula[80];
};

struct mesh_ctx {
	int debuglevel;
	int enabled;
	int commit_all;
	int checkinterval;
	int loop_interval_delta;
	int loop_interval;		/* this pass's end-of-loop pause, from the load */
	int loop_interval_factor;	/* 1, 2 or 3: no, one or two deltas added */
	int max_log_entries;
	int interface_timeout;
	int auto_config;
	int portal_detect;
	int portal_use_default_ipv4;
	int portal_detect_threshold;
	int channel_tracking_checkinterval;
	int mesh_path_cost;
	int mesh_metric_threshold;
	int ssid_suffix_enable;
	int mesh_gate_encryption;
	int mesh_gate_enable;
	int disable_hwmp_forwarding;	/* peers: mesh_fwding 0 */
	int keep_system_ssids;	/* keep AP SSIDs from the wireless config */
	int wpad_no_full;	/* no full wpad (wpad-mbedtls etc) installed */
	int wpad_no_owe;	/* only a mesh only wpad: no OWE */
	int wpad_debuglevel;	/* 0-5, wpa_supplicant -q/-d/-dd */
	int vtun_enable;
	int vtun_deps_missing;	/* vtun off because ip-full or vxlan is missing */
	int vtun_gate_encryption;
	int mesh_multi_interfaces_enabled;
	int mesh_node_mobility_level;
	int mesh_dtim_period;
	int mesh_beacon_interval;
	int use_default_beacon_interval;
	int mesh_rssi_threshold;
	int odhcpd_log_level;
	int mute;
	unsigned long entrynum;
	pid_t pid;

	char log_mountpoint[128];
	char log_mountpoint_wanted[128];	/* set when the configured one is not mounted */
	char last_syslogmessage[512];
	char last_logmsg[512];	/* last message, for the watchdog log */
	char auto_mesh_id[64];		/* hashed id used as mesh_id */
	char auto_mesh_id_raw[128];
	char auto_mesh_key[80];		/* hashed key - never print */
	char auto_mesh_band[16];
	int channel_bandwidth_2g;	/* 20 or 40 MHz */
	char auto_mesh_network[32];
	char mesh_basename[32];
	char portal_channel[32];
	char country[8];
	char mesh_phy_index[8];
	char mesh_gate_base_ssid[64];
	char mesh_gate_key[128];		/* never print */
	char vtun_base_ssid[64];
	char vtun_gate_key[128];		/* never print */
	char tun_id[16];
	char txpower[16];
	char factory_mac[32];
	char device[64];
	char devicemac[32];
	char active_mesh_ifname[64];

	/* portal/peer runtime (tmpdir/is_portal etc.) */
	char detected_state[16];	/* portal|peer */
	char last_state[16];	/* initial|portal|peer */
	char last_role[16];	/* mesh11sd.setup.last_role: role at last boot */
	int peer_prediction_off;	/* wan had a default route at startup */
	char is_portal[32];
	char portal_ula[64];
	char ula_prefix[48];
	char ula_base[32];
	char ula_subnet[8];
	char ula_vxsubnet[8];
	char portal_type[16];
	int link_to_portal;
	/* Main-loop pass counter, and the pass in which portal discovery
	 * last failed, so a dead portal is probed once per pass. */
	unsigned int loop_seq;
	unsigned int portal_fail_seq;
	int portal_metric;
	int portal_hops;
	char portal_mac[32];
	char up_zone[64];
	char default_ipv6_gw[64];
	char default_ipv4_gw[64];
	int failcount;
	int network_restart;
	int firstloop;
	int changed;
	int soft_wifi;		/* mesh_restart_mesh: wifi reload, not down and up */
	int macfixup;
	int daemon_startup;
	int reboot_on_error;
	int reboot_on_wedge;
	int stop_on_error;
	int manage_opennds_startup;
	int swconfig_mac_skip;

	char mesh_backhaul_led[64];
	char mesh_driver[32];
	int mesh_mac_forced_forwarding;
	int gateway_proxy_arp;
	int watchdog_nonvolatile_log;
	char vtun_ip[32];
	char vtun_mask[16];
	int vtun_path_cost;
	int vtun_isolate;
	int move_ethernet_to_vxlan_bridge;
	int connect_show_all;
	char vxlan_group[64]; /* override for create_vxlan_if; empty → ff02::$tun_id */
	char cpe_mode[16];

	char peerlist[MESH11SD_MAX_PEERS][32];
	int peerlist_count;
	char iflist[MESH11SD_MAX_IFACES][32];
	int iflist_count;
	char radios[MESH11SD_MAX_RADIOS][32];
	int radio_count;
	char wiphys[MESH11SD_MAX_RADIOS][16];
	int wiphy_count;
};

/* util */
int mesh_run_capture(char *const argv[], char *out, size_t outlen);
int mesh_get_peer_paths(const char *iface, char *out, size_t outlen);
int mesh_sysfs_read_int(const char *path, int *out);
int mesh_sysfs_write_int_if_changed(const char *path, int want); /* 0=same, 1=wrote, -1=err */
int mesh_sha256_hex(const char *in, char *out, size_t outlen);
int mesh_sha256_hex_echo(const char *in, char *out, size_t outlen); /* v7 echo|sha256sum */
int mesh_sha256_file(const char *path, char *out, size_t outlen);

/* Running vs installed binary (apmond-style). The daemon hashes
 * /proc/<pid>/exe once at start and writes it to tmpdir; status
 * reads that for the running hash, and hashes /usr/sbin/mesh11sd
 * for the installed hash. The path is built before calling
 * sha256sum, because /proc/self/exe in the child is sha256sum. */
#ifndef MESH11SD_SBIN
#define MESH11SD_SBIN "/usr/sbin/mesh11sd"
#endif
#define MESH11SD_RUNNING_SHA MESH11SD_TMPDIR "/running_sha256"
void mesh_identity_init(struct mesh_ctx *ctx);
void mesh_identity_refresh(struct mesh_ctx *ctx);
void mesh_identity_status(char *running, size_t rlen, char *installed, size_t ilen);
int mesh_portal_hint_check(const char *ula, const char *mac);
int mesh_is_installed(const char *package);
int mesh_check_package_any(const char *const *names, int *installed_flags);
int mesh_check_requirements(struct mesh_ctx *ctx); /* 0=ok, -1=unmet; logs on change, then every 3rd call */
int mesh_file_write(const char *path, const char *content);
int mesh_mkdir_p(const char *path);
/* ignore_ip: current network.*.ipaddr (no CIDR) so re-entry is idempotent —
 * v7 only generates once at autostartup; the port calls apply from several
 * sites and must not treat the address we are replacing as "used elsewhere". */
/* avoid_ip/avoid_mask: a subnet the result must not overlap (may be NULL).
 * Candidates whose /24 overlaps a live upstream IPv4 route are skipped. */
int mesh_generate_ipv4_base(struct mesh_ctx *ctx, const char *seed, char *out,
			    size_t outlen, const char *ignore_ip,
			    const char *avoid_ip, const char *avoid_mask);
int mesh_apply_portal_ipv4(struct mesh_ctx *ctx); /* v7 autostartup portal_use_default_ipv4=0 */
void mesh_auto_ipv4_recheck(struct mesh_ctx *ctx); /* auto br-lan / vtun_ip vs upstream subnets */
int mesh_vtun_ip_is_auto(struct mesh_ctx *ctx, const char *ip);
int mesh_ipv4_upstream_clash(struct mesh_ctx *ctx, const char *ip);
void mesh_reserve_bridge_macs(struct mesh_ctx *ctx);
int mesh_fixup_wireless_macaddrs(struct mesh_ctx *ctx); /* v7 ~11225 macaddr UCI before wifi */

/* uci_ops: v7 uncommitted default; commit_all mode honoured by callers */
int mesh_uci_get(const char *tuple, char *buf, size_t buflen);
int mesh_uci_set(const char *tuple, const char *value);
int mesh_uci_add(const char *tuple); /* uci add ... */
int mesh_uci_commit(const char *package);
int mesh_uci_revert(const char *package);
int mesh_uci_changes(const char *package, char *buf, size_t buflen);
void mesh_uci_restage_change(const char *line);
int mesh_uci_commit_option(const char *package, const char *tuple, const char *value);
void mesh_network_mark_applied(void);
int mesh_network_reload_if_changed(struct mesh_ctx *ctx, const char *who);
int mesh_uci_batch_line(const char *line); /* "set foo.bar='baz'" */
int mesh_uci_show_filter(const char *package, const char *grep_pat,
			 char *buf, size_t buflen);

void mesh_ctx_init(struct mesh_ctx *ctx, int is_daemon);
int mesh_ctx_load_setup(struct mesh_ctx *ctx);
void mesh_ctx_reload_setup(struct mesh_ctx *ctx);
int mesh_request_config_reload(void);

/* mesh11sd auto_config test (CLI and ubus) */
#define MESH_AUTO_CONFIG_TEST_OK	0	/* the test can be started */
#define MESH_AUTO_CONFIG_TEST_ON	1	/* auto_config is already on */
#define MESH_AUTO_CONFIG_TEST_RUNNING	2	/* a test is already running */
#define MESH_AUTO_CONFIG_TEST_RESTART	3	/* saved 0, but the daemon runs with it on */
int mesh_auto_config_test_check(struct mesh_ctx *ctx);
int mesh_auto_config_test_running(void);
int mesh_auto_config_test_start(void);

/* options applied only when the daemon starts, as the daemon runs them */
int mesh_write_running_setup(struct mesh_ctx *ctx);
int mesh_running_setup_get(const char *name, char *out, size_t outlen);
int mesh_restart_options_changed(struct mesh_ctx *ctx, char *names, size_t namelen);
int mesh_ubus_run(struct mesh_ctx *ctx);
int mesh_check_config_params(struct mesh_ctx *ctx);
int mesh_param_get(const char *name, char *out, size_t outlen);
void mesh_param_set(const char *name, const char *val);
#define mesh_param_del(name) mesh_param_set((name), NULL)
int mesh_cli_mesh_params(void);
void mesh_manage_opennds(struct mesh_ctx *ctx, const char *action);

void mesh_write_to_syslog(struct mesh_ctx *ctx, const char *debugtype, const char *msg);
void mesh_write_log(struct mesh_ctx *ctx, const char *debugtype, const char *msg);
int mesh_is_mountpoint(const char *path);
void mesh_check_log_mountpoint(struct mesh_ctx *ctx); /* warns every 3rd call while on the /tmp fallback */
int mesh_manage_wpad_loglevel(struct mesh_ctx *ctx); /* v7 manage_wpad_loglevel */
void mesh_warn_v7_defaults(struct mesh_ctx *ctx); /* startup: defaults changed since v7 */
int mesh_read_log(struct mesh_ctx *ctx, int follow);
void mesh_log_info(struct mesh_ctx *ctx, const char *fmt, ...);
void mesh_log_debug(struct mesh_ctx *ctx, const char *fmt, ...);
void mesh_log_notice(struct mesh_ctx *ctx, const char *fmt, ...);
void mesh_log_warn(struct mesh_ctx *ctx, const char *fmt, ...);
void mesh_log_err(struct mesh_ctx *ctx, const char *fmt, ...);
void mesh_watchdog_log(struct mesh_ctx *ctx); /* last message to flash, if enabled */
void mesh_watchdog_log_check(struct mesh_ctx *ctx); /* re-read option, warn */

int mesh_is_hex(const char *s);
int mesh_str_to_hex(const char *in, char *out, size_t outlen);
int mesh_hex_to_str(const char *in, char *out, size_t outlen);
int mesh_is_ipv4addr_valid(const char *s, char *canon, size_t canonlen);

int mesh_get_factory_mac(struct mesh_ctx *ctx, char *mac_out, size_t mac_len);

/* wireless helpers */
int mesh_get_mesh_iflist(struct mesh_ctx *ctx);
int mesh_wait_for_interface(struct mesh_ctx *ctx, const char *ifname, char *status_out, size_t status_len);
int mesh_wait_for_wifi_enabled(struct mesh_ctx *ctx); /* after wifi: hostapd/wpa ENABLED and live in the kernel */
void mesh_wifi_check_after(struct mesh_ctx *ctx, const char *why); /* after our own network/wifi reload or vxlan attach */
int mesh_iface_is_up(const char *ifname); /* non-blocking; 1=up/unknown, 0=down/absent */
int mesh_ensure_iface_arp_multicast(struct mesh_ctx *ctx, const char *ifname);
int mesh_radiophy(const char *radio_or_section, char *phy_out, size_t phy_len);
int mesh_phy_is_multi_band(const char *phy); /* v7 MLO wiphy radios section */
int mesh_phy_info_has(const char *phy, const char *needle); /* stream iw phy info */
int mesh_get_wiphys(struct mesh_ctx *ctx);
int mesh_get_valid_channels(char *out, size_t outlen);
int mesh_is_channel_valid(const char *band, const char *channel);
int mesh_refresh_bridgemac(struct mesh_ctx *ctx);
int mesh_sys_setup(struct mesh_ctx *ctx);
int mesh_set_txpower_uci(struct mesh_ctx *ctx);
int mesh_apply_txpower(struct mesh_ctx *ctx, int dbm);
int mesh_cli_txpower(struct mesh_ctx *ctx, const char *arg);
int mesh_cli_stations(struct mesh_ctx *ctx);
int mesh_cli_country(struct mesh_ctx *ctx, const char *code);
int mesh_cli_mesh_rssi_threshold(struct mesh_ctx *ctx, const char *dir, int force);

/* auto_config / backups */
int mesh_backup_defaults(struct mesh_ctx *ctx);
int mesh_backup_configs(struct mesh_ctx *ctx);
int mesh_auto_config(struct mesh_ctx *ctx);
int mesh_mesh_gate_state(struct mesh_ctx *ctx);
int mesh_restart_mesh(struct mesh_ctx *ctx);
int mesh_all_nodes_rssi_update(struct mesh_ctx *ctx);
int mesh_apply_mesh_params(struct mesh_ctx *ctx);

/* portal / peer */
int mesh_get_portal_state(struct mesh_ctx *ctx);
int mesh_wan_upstream_present(struct mesh_ctx *ctx);
int mesh_portal_probe(const char *addr);
int mesh_check_portal(struct mesh_ctx *ctx);
int mesh_ensure_portal_dhcp_force(struct mesh_ctx *ctx);
int mesh_ensure_portal_vtun_dnsmasq(struct mesh_ctx *ctx);
int mesh_portal_watchdog(struct mesh_ctx *ctx);
int mesh_check_wedged_radio(struct mesh_ctx *ctx); /* 1 = reboot requested */
int mesh_restart_radio_of_iface(struct mesh_ctx *ctx, const char *ifname); /* full wifi down/up of its radio */
void mesh_peer_reapply(struct mesh_ctx *ctx);   /* peer overlay again */
void mesh_peer_stage_uci(struct mesh_ctx *ctx);  /* peer network/dhcp values */
int mesh_predicted_peer(struct mesh_ctx *ctx);   /* last_role peer, mode 1 */
void mesh_check_peer_prediction(struct mesh_ctx *ctx); /* startup, mode 1 */
void mesh_mbp_stage_lan(struct mesh_ctx *ctx);   /* mode 4 lan: dhcp client, ULA RA */
int mesh_mbp_conf(struct mesh_ctx *ctx);         /* mode 4 one-shot forced portal */
void mesh_portal_reapply(struct mesh_ctx *ctx); /* portal runtime again */
int mesh_set_ula_prefix(struct mesh_ctx *ctx, const char *mode);
int mesh_get_portal_ula(struct mesh_ctx *ctx, const char *mode);
/* Split fdxx:xxxx:xxxx:subnet::1 into base (first 3 hextets) and subnet. */
int mesh_ula_parts_from_addr(const char *addr, char *base, size_t baselen,
			     char *subnet, size_t subnetlen);
int mesh_manage_fallback_ula_route(struct mesh_ctx *ctx); /* v7 ULA ::1 + EUI64 */
int mesh_get_portal_type(struct mesh_ctx *ctx);
int mesh_restore_ipv4(struct mesh_ctx *ctx);
int mesh_check_odhcpd(struct mesh_ctx *ctx);
int mesh_ccpy_setup(struct mesh_ctx *ctx);
int mesh_get_peers(struct mesh_ctx *ctx);
/* node_ula and node_mac for mesh path destinations, from the connectlist
 * and one mpp dump. No pings. Returns the number of known entries. */
int mesh_lookup_path_ulas(struct mesh_ctx *ctx, const char *mesh_ifname,
			  struct mesh_path_ula *out, int max);
int mesh_detect_mbp_upstream(struct mesh_ctx *ctx);
int mesh_detect_cpe_upstream(struct mesh_ctx *ctx);
/* cpe.c: portal_detect 3 */
int mesh_cpe_stage_network(struct mesh_ctx *ctx);
int mesh_cpe_conf(struct mesh_ctx *ctx);
int mesh_cpe_discovery_rule(struct mesh_ctx *ctx);
int mesh_detect_l3_upstream(struct mesh_ctx *ctx);
int mesh_update_known_portals_from_ras(struct mesh_ctx *ctx);
int mesh_calc_airtime_metric(struct mesh_ctx *ctx, const char *peer_mac,
			     int *metric_out, int *hops_out);
int mesh_get_metrics_from_ula(struct mesh_ctx *ctx, const char *ula,
			      int *metric_out, int *hops_out, char *peer_mac, size_t peer_len);
int mesh_portal_ula_discover(struct mesh_ctx *ctx);

/* bridge / vxlan / STP */
int mesh_convert_to_la(const char *mac, char *out, size_t outlen);
int mesh_convert_from_la(const char *mac, char *out, size_t outlen);
int mesh_get_indexed_mac(struct mesh_ctx *ctx, const char *devname, char *out, size_t outlen);
int mesh_set_bridge_mac_addresses(struct mesh_ctx *ctx);
int mesh_set_root_bridge_priority(struct mesh_ctx *ctx);
int mesh_check_vtunnel(struct mesh_ctx *ctx);
int mesh_vtunnel_preconfigure(struct mesh_ctx *ctx);
int mesh_network_preconfigure(struct mesh_ctx *ctx);
int mesh_create_vxlan_if(struct mesh_ctx *ctx);
int mesh_update_vxlan_for_active_portal(struct mesh_ctx *ctx);
int mesh_block_bridge_loops(struct mesh_ctx *ctx);
int mesh_check_mesh_phantom(struct mesh_ctx *ctx); /* v7 phantom mpath del */
int mesh_pin_active_portal_arp(struct mesh_ctx *ctx); /* v7 ARP pin */
int mesh_pin_active_portal_arp_clear(struct mesh_ctx *ctx);
int mesh_move_ethernet_to_vxlan_bridge(struct mesh_ctx *ctx);
int mesh_ensure_wan_on_vxlan_bridge(struct mesh_ctx *ctx, int do_reload); /* modes 4|5 */
int mesh_mbp_vtunlan(struct mesh_ctx *ctx, int do_reload); /* mode 4 L2 trunk vtunlan */
void mesh_check_accept_ra(struct mesh_ctx *ctx); /* v7 per-pass accept_ra */
void mesh_check_mtu(struct mesh_ctx *ctx); /* per-pass baby-jumbo mtu */
void mesh_check_brport_flags(struct mesh_ctx *ctx); /* per-pass mesh port flags */
int mesh_wifi_chipset_detect(struct mesh_ctx *ctx); /* writes tmpdir/wifidetect */
void mesh_status_to_apmond(struct mesh_ctx *ctx); /* "mesh" extension block, if apmond */
int mesh_status_capture(struct mesh_ctx *ctx, char *out, size_t outlen);
int mesh_probe_interface_mac(struct mesh_ctx *ctx);
int mesh_set_iface_path_cost(struct mesh_ctx *ctx, int path_cost,
			     const char *bridge, const char *iface);

/* mobility / HWMP / channel / gate */
int mesh_mobility_settings(struct mesh_ctx *ctx, const char *mode);
int mesh_mobility_phywide_differs(struct mesh_ctx *ctx);
int mesh_mobility_apply_phywide(struct mesh_ctx *ctx); /* 1 if a value was written */
int mesh_phy_rts_display(const char *phy, char *out, size_t outlen); /* live or unsupported */
int mesh_rootmode(struct mesh_ctx *ctx);
int mesh_check_path_changes(struct mesh_ctx *ctx);
int mesh_path_lookup_lifetime(const char *mac, long *lifetime_ms);
int mesh_check_channel(struct mesh_ctx *ctx);
int mesh_check_gate(struct mesh_ctx *ctx);
int mesh_scan_channel(struct mesh_ctx *ctx);
int mesh_fix_mesh_noscan(struct mesh_ctx *ctx);

/* remote CLI ops */
int mesh_cli_connect(struct mesh_ctx *ctx, int argc, char **argv);
int mesh_cli_copy(struct mesh_ctx *ctx, int argc, char **argv);
int mesh_cli_mesh_node_mobility_level(struct mesh_ctx *ctx, const char *arg);
int mesh_cli_force_ipv4_download(struct mesh_ctx *ctx);
int mesh_cli_download_revert_to_default(struct mesh_ctx *ctx);
int mesh_cli_dhcp4_renew(struct mesh_ctx *ctx, const char *dev);
int mesh_cli_is_installed(struct mesh_ctx *ctx, const char *pkg);

/* commit / revert */
int mesh_cli_commit_changes(struct mesh_ctx *ctx, int argc, char **argv);
int mesh_cli_commit_all(struct mesh_ctx *ctx, int argc, char **argv);
int mesh_cli_revert_all(struct mesh_ctx *ctx, int argc, char **argv);
int mesh_cli_restore_all(struct mesh_ctx *ctx, int argc, char **argv);
void mesh_restore_defaults(int keep_own);     /* stock configs back, portal copies gone */
int mesh_maybe_silent_commit_all(struct mesh_ctx *ctx);
int mesh_commit_portal_config(struct mesh_ctx *ctx); /* auto_config=1, before detection */

/* managed: keep LuCI usable (docs/LUCI-DESIGN.md) */
int mesh_managed_mode(struct mesh_ctx *ctx);
int mesh_managed_pass(struct mesh_ctx *ctx, int auto_config_done);
void mesh_managed_startup(struct mesh_ctx *ctx);
int mesh_write_portal_copies(struct mesh_ctx *ctx, const char *const *pkgs);
void mesh_apply_autostartup_uci(struct mesh_ctx *ctx);

/* MAC addresses set by mesh11sd's MAC walk and fixup (never committed) */
#define MESH_OWN_MACS_MAX 32
struct mesh_own_mac {
	char sect[64];
	char val[32];
};
int mesh_own_macs_find(struct mesh_ctx *ctx, const char *conf,
		       struct mesh_own_mac *tab, int max);
void mesh_own_macs_strip(const char *conf, const struct mesh_own_mac *tab, int n);
void mesh_own_macs_set(const char *conf, const struct mesh_own_mac *tab, int n);
void mesh_clear_own_macaddrs(struct mesh_ctx *ctx);

/* apmond-style JSON (Spod) — reuse for status etc. */
void mesh_json_str(const char *in, char *out, size_t outlen);
void mesh_json_field(const char *indent, const char *key, const char *value, int last);
void mesh_json_field_int(const char *indent, const char *key, long value, int last);
void mesh_json_field_uint(const char *indent, const char *key,
			  unsigned long long value, int last);

int mesh_cli_status(struct mesh_ctx *ctx);
int mesh_set_led(struct mesh_ctx *ctx, const char *action);
int mesh_check_mesh_active_led(struct mesh_ctx *ctx);
int mesh_get_node_type_code(struct mesh_ctx *ctx, char *out, size_t outlen);
int mesh_get_mesh_params_dump(const char *iface, char *out, size_t outlen);

int mesh_cli_dispatch(struct mesh_ctx *ctx, int argc, char **argv);
int mesh_daemon_run(struct mesh_ctx *ctx);

#endif
