/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Fast check for a wedged mt76/mac80211 radio. When the hardware TX ring
 * stops, the fair queue fills and airtime stays pending. A network restart
 * or wifi reload cannot recover it; only a reboot can.
 */
#include "mesh11sd.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef WEDGED_SYS_NET
#define WEDGED_SYS_NET "/sys/class/net"
#endif
#ifndef WEDGED_DEBUGFS
#define WEDGED_DEBUGFS "/sys/kernel/debug/ieee80211"
#endif
#ifndef WEDGED_UPTIME
#define WEDGED_UPTIME "/proc/uptime"
#endif

#define WEDGED_SAMPLES 3		/* consecutive daemon loop passes */
#define WEDGED_MIN_UPTIME 180		/* seconds; prevents a reboot loop */
#define WEDGED_MC_LIMIT 50000		/* microseconds */
#define WEDGED_BE_LIMIT 5000		/* microseconds */

struct wedged_sample {
	unsigned int backlog;
	unsigned int limit;
	unsigned int be;
	unsigned int mc;
	char mc_name[8];
};

struct wedged_radio {
	char phy[32];
	char ifname[32];
	int count;		/* consecutive wedged samples */
	int seen;		/* seen in this pass */
	int deferred;		/* minimum uptime message already logged */
	int skipped;		/* reboot_on_error=0 message already logged */
};

static struct wedged_radio wedged_radios[MESH11SD_MAX_IFACES];

static int wedged_uint(const char *s, unsigned int *out)
{
	const char *p;
	unsigned long v;

	if (!s[0])
		return -1;
	for (p = s; *p; p++) {
		if (*p < '0' || *p > '9')
			return -1;
	}
	errno = 0;
	v = strtoul(s, NULL, 10);
	if (errno || v > UINT_MAX)
		return -1;
	*out = (unsigned int)v;
	return 0;
}

/* Kernel format: "R fq_backlog 780" and "RW fq_limit 800".
 * Also accept the same fields without the access column. */
static int wedged_read_aqm(const char *phy, struct wedged_sample *s)
{
	char path[256], line[256];
	FILE *f;
	int have_backlog = 0, have_limit = 0, bad = 0;

	snprintf(path, sizeof(path), WEDGED_DEBUGFS "/%.31s/aqm", phy);
	f = fopen(path, "r");
	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		char a[32] = "", b[32] = "", c[32] = "", extra[32] = "";
		const char *name, *value;
		int n = sscanf(line, "%31s %31s %31s %31s", a, b, c, extra);

		if (n == 3 && (!strcmp(a, "R") || !strcmp(a, "RW"))) {
			name = b;
			value = c;
		} else if (n == 2) {
			name = a;
			value = b;
		} else {
			continue;
		}
		if (!strcmp(name, "fq_backlog")) {
			if (wedged_uint(value, &s->backlog) != 0)
				bad = 1;
			else
				have_backlog = 1;
		} else if (!strcmp(name, "fq_limit")) {
			if (wedged_uint(value, &s->limit) != 0)
				bad = 1;
			else
				have_limit = 1;
		}
	}
	if (ferror(f))
		bad = 1;
	fclose(f);
	return !bad && have_backlog && have_limit ? 0 : -1;
}

/* Rows are "BE     8 us" and "MC     51016 us". OpenWrt 25.12 calls the
 * multicast row MC; SNAPSHOT / kernel 6.18 calls it BC/MC. */
static int wedged_read_aql(const char *phy, struct wedged_sample *s)
{
	char path[256], line[256];
	FILE *f;
	int found = 0, bad = 0;

	snprintf(path, sizeof(path), WEDGED_DEBUGFS "/%.31s/aql_pending", phy);
	f = fopen(path, "r");
	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		char ac[32] = "", value[32] = "", unit[32] = "", extra[32] = "";
		int n = sscanf(line, "%31s %31s %31s %31s", ac, value, unit, extra);
		unsigned int v;
		int multicast;

		if (n < 1)
			continue;
		multicast = !strcmp(ac, "MC") || !strcmp(ac, "BC/MC");
		if (!multicast && strcmp(ac, "BE") != 0)
			continue;
		if (n != 3 || strcmp(unit, "us") != 0 || wedged_uint(value, &v) != 0) {
			bad = 1;
			continue;
		}
		found = 1;
		if (multicast) {
			s->mc = v;
			snprintf(s->mc_name, sizeof(s->mc_name), "%s",
				 !strcmp(ac, "MC") ? "MC" : "BC/MC");
		} else {
			s->be = v;
		}
	}
	if (ferror(f))
		bad = 1;
	fclose(f);
	return !bad && found ? 0 : -1;
}

/* 1 = wedged, 0 = clean, -1 = debugfs absent, unreadable or unrecognised. */
static int wedged_read_sample(const char *phy, struct wedged_sample *s)
{
	memset(s, 0, sizeof(*s));
	if (wedged_read_aqm(phy, s) != 0 || wedged_read_aql(phy, s) != 0)
		return -1;
	if (s->limit == 0)
		return 0;
	if ((uint64_t)s->backlog * 100 < (uint64_t)s->limit * 75)
		return 0;
	return s->mc >= WEDGED_MC_LIMIT || s->be >= WEDGED_BE_LIMIT;
}

static int wedged_uptime(unsigned long *uptime)
{
	FILE *f = fopen(WEDGED_UPTIME, "r");
	int rc = -1;

	if (!f)
		return -1;
	if (fscanf(f, "%lu", uptime) == 1)
		rc = 0;
	fclose(f);
	return rc;
}

/* Resolve the phy of a mesh interface and record it once per pass. */
static void wedged_add_iface(const char *ifname)
{
	char path[256], phy[32];
	FILE *f;
	int i, free_slot = -1;

	if (!ifname || !ifname[0] || strchr(ifname, '/'))
		return;
	snprintf(path, sizeof(path), WEDGED_SYS_NET "/%.63s/phy80211/name", ifname);
	f = fopen(path, "r");
	if (!f)
		return;
	if (fscanf(f, "%31s", phy) != 1) {
		fclose(f);
		return;
	}
	fclose(f);
	if (strchr(phy, '/') || !strcmp(phy, ".") || !strcmp(phy, ".."))
		return;

	for (i = 0; i < MESH11SD_MAX_IFACES; i++) {
		if (!strcmp(wedged_radios[i].phy, phy)) {
			wedged_radios[i].seen = 1;
			return;
		}
		if (!wedged_radios[i].phy[0] && free_slot < 0)
			free_slot = i;
	}
	if (free_slot >= 0) {
		struct wedged_radio *r = &wedged_radios[free_slot];

		memset(r, 0, sizeof(*r));
		snprintf(r->phy, sizeof(r->phy), "%s", phy);
		snprintf(r->ifname, sizeof(r->ifname), "%.31s", ifname);
		r->seen = 1;
	}
}

/* Find mesh interfaces through sysfs and what the daemon already knows.
 * No iw commands: a wedged radio must not hold up this check. */
static void wedged_find_radios(struct mesh_ctx *ctx)
{
	DIR *d;
	struct dirent *e;
	const char *base = ctx->mesh_basename[0] ? ctx->mesh_basename : "m-11s-";
	int i;

	for (i = 0; i < MESH11SD_MAX_IFACES; i++)
		wedged_radios[i].seen = 0;

	wedged_add_iface(ctx->active_mesh_ifname);
	if (!ctx->active_mesh_ifname[0]) {
		FILE *f = fopen(MESH11SD_TMPDIR "/active_mesh_ifname", "r");

		if (f) {
			char line[128], ifname[64];
			char *p;

			if (fgets(line, sizeof(line), f) &&
			    (p = strstr(line, "active_mesh_ifname=\"")) != NULL &&
			    sscanf(p + 20, "%63[^\"]", ifname) == 1)
				wedged_add_iface(ifname);
			fclose(f);
		}
	}
	for (i = 0; i < ctx->iflist_count && i < MESH11SD_MAX_IFACES; i++)
		wedged_add_iface(ctx->iflist[i]);

	d = opendir(WEDGED_SYS_NET);
	if (d) {
		while ((e = readdir(d)) != NULL) {
			if (!strncmp(e->d_name, base, strlen(base)))
				wedged_add_iface(e->d_name);
		}
		closedir(d);
	}

	/* A radio whose mesh interface is gone starts again from zero. */
	for (i = 0; i < MESH11SD_MAX_IFACES; i++) {
		if (!wedged_radios[i].seen)
			memset(&wedged_radios[i], 0, sizeof(wedged_radios[i]));
	}
}

/*
 * Called once at the start of every daemon loop pass, on peers and portals,
 * before channel scans and network restarts. Returns 1 if a reboot was
 * requested, so the caller skips the rest of the pass.
 */
int mesh_check_wedged_radio(struct mesh_ctx *ctx)
{
	int i;

	wedged_find_radios(ctx);
	for (i = 0; i < MESH11SD_MAX_IFACES; i++) {
		struct wedged_radio *r = &wedged_radios[i];
		struct wedged_sample s;
		unsigned long uptime = 0;
		char stuck[96];
		char *argv[] = { "reboot", NULL };

		if (!r->phy[0])
			continue;
		if (wedged_read_sample(r->phy, &s) != 1) {
			/* clean sample, or nothing readable: start again */
			r->count = 0;
			r->deferred = 0;
			r->skipped = 0;
			continue;
		}
		if (r->count < WEDGED_SAMPLES)
			r->count++;

		if (s.mc >= WEDGED_MC_LIMIT && s.be >= WEDGED_BE_LIMIT)
			snprintf(stuck, sizeof(stuck), "%s %u us, BE %u us",
				 s.mc_name, s.mc, s.be);
		else if (s.mc >= WEDGED_MC_LIMIT)
			snprintf(stuck, sizeof(stuck), "%s %u us", s.mc_name, s.mc);
		else
			snprintf(stuck, sizeof(stuck), "BE %u us", s.be);

		if (r->count < WEDGED_SAMPLES) {
			mesh_log_debug(ctx,
				       "wedged radio check: phy [ %s ] fq_backlog/fq_limit [ %u/%u ] aql_pending [ %s ], sample %d of %d",
				       r->phy, s.backlog, s.limit, stuck,
				       r->count, WEDGED_SAMPLES);
			continue;
		}

		/* As in mesh_portal_watchdog(), reboot_on_error=0 prevents a
		 * reboot. Log once per wedge episode and carry on with the loop. */
		if (!ctx->reboot_on_error) {
			if (!r->skipped) {
				mesh_log_err(ctx,
					     "wedged radio on phy [ %s ] (%s): fq_backlog/fq_limit [ %u/%u ] aql_pending [ %s ] for %d consecutive samples; reboot skipped because reboot_on_error=0",
					     r->phy, r->ifname, s.backlog, s.limit,
					     stuck, r->count);
				mesh_watchdog_log(ctx);
				r->skipped = 1;
			}
			continue;
		}

		if (wedged_uptime(&uptime) != 0 || uptime < WEDGED_MIN_UPTIME) {
			if (!r->deferred) {
				mesh_log_warn(ctx,
					      "wedged radio on phy [ %s ]: fq_backlog/fq_limit [ %u/%u ] aql_pending [ %s ]; reboot delayed until uptime is at least %d seconds",
					      r->phy, s.backlog, s.limit, stuck,
					      WEDGED_MIN_UPTIME);
				r->deferred = 1;
			}
			continue;
		}

		mesh_log_err(ctx,
			     "wedged radio on phy [ %s ] (%s): fq_backlog/fq_limit [ %u/%u ] aql_pending [ %s ] for %d consecutive samples; rebooting node",
			     r->phy, r->ifname, s.backlog, s.limit, stuck, r->count);
		mesh_watchdog_log(ctx);
		mesh_run_capture(argv, NULL, 0);
		return 1;
	}
	return 0;
}
