/*
 * cn_update.c: upgrade every server of the network with one oper command.
 *
 * The ircd never runs anything. It writes "prepare|apply <version> <run>" into a request file; a fixed local agent
 * (cn-update-agent) verifies the signed release, builds, switches, rolls back, and writes the result into a status
 * file. The only things that travel between servers are a version number, a run number and a state word.
 *
 * update.conf, next to the running ircd.conf (no file = the module is idle):
 *     spool <dir>            shared with the agent (its state_dir): request, status, heartbeat
 *     coordinator <server>   the only server whose PREPARE/GO are obeyed; UPDATE is run there
 *     interval 2             seconds between ticks
 *     remote_on yes          like a remote REHASH: opers of any server may switch this one on and off (no = local only)
 *     always_on no           yes = no need to switch it on first
 *
 * OFF BY DEFAULT: a server takes part only after UPDATE ON (from any server, `UPDATE ON *` for all of them), and
 * switches itself off again when the time is over.
 *   only read by the coordinator:
 *     expect <server>        must be linked for UPDATE START (repeat); catches a server that is split away
 *     first <server>         upgraded before everybody else (the test server)
 *     skip <server>          never touched (services servers are always skipped)
 *     prepare_timeout 3600
 *     node_timeout 900
 *     final_delay 60         seconds the whole network must be back before users get the "completed" notice
 *
 * Users get a network-wide notice before the first restart and another at the end (or if the run stops after a
 * restart). A run that fails while preparing is not announced to them: nothing happened.
 *
 * Order: `first`, then the servers farthest from the coordinator (leaves before hubs), among equals the one with the
 * fewest users, and the coordinator last. One server at a time, and the next one only when the whole list is linked
 * again. Any failure or timeout stops the run: nobody gets a GO that did not come from a live coordinator.
 *
 * Oper command (privilege oper:update): UPDATE ON [hours] [server] | OFF [server] | STATUS [server]   (on any server)
 *                                       UPDATE START <x.y.z> | ABORT                         (on any server: the coordinator is asked)
 *
 *   coordinator -> servers   ENCAP <mask> CNUPDATE PREPARE|GO|ASK <version> <run>
 *   server -> coordinator    ENCAP <coordinator> CNUPDATE STATE <version> <run> <state> [:reason]
 *   oper   -> coordinator    ENCAP <coordinator> CNUPDATE START <version> - | ABORT - -   (from a server update.conf lists)
 *   oper   -> servers        ENCAP <mask> CNUPDATE SWITCH <hours, 0 = off> -
 *   oper   -> servers        ENCAP <mask> CNUPDATE STATUS - -     (every match answers the oper with a notice)
 */

#include "stdinc.h"
#include "modules.h"
#include "client.h"
#include "ircd.h"
#include "send.h"
#include "msg.h"
#include "parse.h"
#include "hash.h"
#include "numeric.h"
#include "s_conf.h"
#include "s_newconf.h"
#include "s_serv.h"
#include "defaults.h"
#include "rb_event.h"
#include "logger.h"

static const char cnu_desc[] = "Network upgrade: one command, one server at a time, through a local signed-release agent.";

#define CNU_CONF   "update.conf"
#define CNU_STATE  "coordinator.state"
#define CNU_NODES  64
#define CNU_LIST   32

enum cnu_phase { PH_IDLE, PH_PREPARE, PH_ROLL, PH_DONE, PH_FAILED, PH_ABORTED };
static const char *phase_name[] = { "idle", "preparing", "upgrading", "done", "FAILED", "aborted" };

enum node_state { ND_WAIT, ND_READY, ND_GOING, ND_DONE, ND_FAILED };
static const char *node_name[] = { "preparing", "ready", "upgrading", "done", "FAILED" };

struct cnu_node
{
	char name[HOSTLEN + 1];
	int state;
};

static char cfg_spool[PATH_MAX - 64], cfg_coord[HOSTLEN + 1], cfg_first[HOSTLEN + 1];
static char cfg_expect[CNU_LIST][HOSTLEN + 1], cfg_skip[CNU_LIST][HOSTLEN + 1];
static int cfg_nexpect, cfg_nskip;
static int cfg_interval = 2, cfg_prepare_timeout = 3600, cfg_node_timeout = 900, cfg_final_delay = 60;
static bool cfg_remote_on, cfg_always_on;

static struct cnu_node nodes[CNU_NODES];
static int nnodes;
static int phase = PH_IDLE;
static char run_version[16], run_id[16], run_reason[256];
static time_t deadline, whole_since;
static bool announced;           /* users have been told that restarts are happening */
static struct ev_entry *cnu_ev;

static void mo_update(struct MsgBuf *, struct Client *, struct Client *, int, const char **);
static void me_cnupdate(struct MsgBuf *, struct Client *, struct Client *, int, const char **);
static void cnu_tick(void *);

struct Message update_msgtab = {
	"UPDATE", 0, 0, 0, 0,
	{mg_ignore, mg_not_oper, mg_ignore, mg_ignore, mg_ignore, {mo_update, 2}}
};
struct Message cnupdate_msgtab = {
	"CNUPDATE", 0, 0, 0, 0,
	{mg_ignore, mg_ignore, mg_ignore, mg_ignore, {me_cnupdate, 4}, mg_ignore}
};

mapi_clist_av1 cnu_clist[] = { &update_msgtab, &cnupdate_msgtab, NULL };

/* ---- small helpers ------------------------------------------------------------------------------------------ */

static bool
valid_version(const char *s)
{
	int part, digits;

	for (part = 0; part < 3; part++)
	{
		for (digits = 0; IsDigit(*s); s++)
			digits++;
		if (digits < 1 || digits > 3)
			return false;
		if (part < 2 && *s++ != '.')
			return false;
	}

	/* optional revision: a hotfix build of the same release, e.g. 1.5.0-2 (same rule as cn-update-agent) */
	if (*s == '-')
	{
		for (s++, digits = 0; IsDigit(*s); s++)
			digits++;
		if (digits < 1 || digits > 3)
			return false;
	}
	return *s == '\0';
}

static bool
valid_run(const char *s)
{
	size_t n = strspn(s, "0123456789");

	return n > 0 && n < sizeof run_id && s[n] == '\0';
}

static const char *
my_build(void)
{
	/* the binary is installed in <ircd_dir>-rel/<commit>, which is what the agent compares with */
	const char *slash = strrchr(ircd_paths[IRCD_PATH_PREFIX], '/');

	return slash != NULL ? slash + 1 : ircd_paths[IRCD_PATH_PREFIX];
}

static bool
am_coordinator(void)
{
	return !irccmp(cfg_coord, me.name);
}

static void
cnu_note(const char *fmt, ...)
{
	char buf[320];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(buf, sizeof buf, fmt, ap);
	va_end(ap);
	sendto_realops_snomask(SNO_GENERAL, L_ALL | L_NETWIDE, "cn_update: %s", buf);
	ilog(L_SERVER, "cn_update: %s", buf);
}

/* write-then-rename, so the other side never reads half a file */
static bool
spool_write(const char *name, const char *text)
{
	char path[PATH_MAX], tmp[PATH_MAX + 8];
	FILE *f;
	bool ok;

	snprintf(path, sizeof path, "%s/%s", cfg_spool, name);
	snprintf(tmp, sizeof tmp, "%s.ircd", path);
	if ((f = fopen(tmp, "w")) == NULL)
		return false;
	ok = fputs(text, f) >= 0;
	ok = fclose(f) == 0 && ok;
	return ok && rename(tmp, path) == 0;
}

static void
request(const char *action, const char *version, const char *run)
{
	char line[64];

	snprintf(line, sizeof line, "%s %s %s\n", action, version, run);
	if (!spool_write("request", line))
		cnu_note("cannot write the request in %s", cfg_spool);
}

/* "<STATE> <version> <run> [reason]" as the agent writes it; false unless it is about this very run */
static bool
agent_status(const char *version, const char *run, char *state, size_t slen, char *reason, size_t rlen)
{
	char path[PATH_MAX], line[400], *tok, *save = NULL;
	FILE *f;

	snprintf(path, sizeof path, "%s/status", cfg_spool);
	if ((f = fopen(path, "r")) == NULL)
		return false;
	if (fgets(line, sizeof line, f) == NULL)
		line[0] = '\0';
	fclose(f);
	line[strcspn(line, "\r\n")] = '\0';

	if ((tok = strtok_r(line, " ", &save)) == NULL)
		return false;
	rb_strlcpy(state, tok, slen);
	if ((tok = strtok_r(NULL, " ", &save)) == NULL || strcmp(tok, version))
		return false;
	if ((tok = strtok_r(NULL, " ", &save)) == NULL || strcmp(tok, run))
		return false;
	rb_strlcpy(reason, save != NULL ? save : "", rlen);
	return true;
}

static void
send_cmd(const char *target, const char *sub)
{
	sendto_match_servs(&me, target, CAP_ENCAP, NOCAPS, "ENCAP %s CNUPDATE %s %s %s",
			   target, sub, run_version, run_id);
}

/* ---- the switch --------------------------------------------------------------------------------------------- */

#define CNU_ARMED     "armed"
#define CNU_ON_HOURS  24
#define CNU_ON_MAX    72

/* on disk, because the server restarts in the middle of an upgrade */
static time_t
armed_until(void)
{
	char path[PATH_MAX];
	long when = 0;
	FILE *f;

	snprintf(path, sizeof path, "%s/%s", cfg_spool, CNU_ARMED);
	if ((f = fopen(path, "r")) == NULL)
		return 0;
	if (fscanf(f, "%ld", &when) != 1)
		when = 0;
	fclose(f);
	return when > rb_current_time() ? when : 0;
}

/* who switched it on: the second line of the same file (a file without one just gives an empty name) */
static void
armed_by(char *who, size_t len)
{
	char path[PATH_MAX], line[96];
	FILE *f;

	who[0] = '\0';
	snprintf(path, sizeof path, "%s/%s", cfg_spool, CNU_ARMED);
	if ((f = fopen(path, "r")) == NULL)
		return;
	if (fgets(line, sizeof line, f) != NULL && fgets(line, sizeof line, f) != NULL)
	{
		line[strcspn(line, "\r\n")] = '\0';
		rb_strlcpy(who, line, len);
	}
	fclose(f);
}

static bool
is_on(void)
{
	return cfg_always_on || armed_until() != 0;
}

static void
set_switch(struct Client *source_p, int hours)
{
	char line[96];

	if (hours > CNU_ON_MAX)
		hours = CNU_ON_MAX;
	if (hours > 0)
		snprintf(line, sizeof line, "%ld\n%s\n", (long)rb_current_time() + hours * 3600L, source_p->name);
	else
		snprintf(line, sizeof line, "0\n");
	if (!spool_write(CNU_ARMED, line))
	{
		sendto_one_notice(source_p, ":UPDATE: %s cannot write in %s", me.name, cfg_spool);
		return;
	}
	if (hours > 0)
		cnu_note("%s switched upgrades ON on %s for %d hours", source_p->name, me.name, hours);
	else
		cnu_note("%s switched upgrades OFF on %s", source_p->name, me.name);
	sendto_one_notice(source_p, ":UPDATE: %s is now %s", me.name, hours > 0 ? "on" : "off");
}

/* the switch runs out on its own: say so once (and mark it off on disk) instead of going quiet */
static void
armed_expiry_note(void)
{
	char path[PATH_MAX], who[96];
	long when = 0;
	FILE *f;

	if (cfg_always_on)
		return;
	snprintf(path, sizeof path, "%s/%s", cfg_spool, CNU_ARMED);
	if ((f = fopen(path, "r")) == NULL)
		return;
	if (fscanf(f, "%ld", &when) != 1)
		when = 0;
	fclose(f);
	if (when == 0 || when > rb_current_time())
		return;
	armed_by(who, sizeof who);
	if (!spool_write(CNU_ARMED, "0\n"))
		return;
	cnu_note("upgrades switched OFF on %s: the time ran out%s%s", me.name,
		 who[0] != '\0' ? ", it was switched on by " : "", who);
}

/* ---- configuration and saved state -------------------------------------------------------------------------- */

static void
confpath(const char *dir, const char *name, char *buf, size_t len)
{
	const char *cf = ConfigFileEntry.configfile;
	const char *slash = cf != NULL ? strrchr(cf, '/') : NULL;

	if (dir != NULL)
		snprintf(buf, len, "%s/%s", dir, name);
	else if (slash == NULL)
		snprintf(buf, len, "%s/%s", ircd_paths[IRCD_PATH_ETC], name);
	else
		snprintf(buf, len, "%.*s/%s", (int)(slash - cf), cf, name);
}

static void
load_conf(void)
{
	char path[PATH_MAX], line[PATH_MAX + 32], *key, *value, *save;
	struct stat st;
	FILE *f;

	cfg_spool[0] = cfg_coord[0] = cfg_first[0] = '\0';
	cfg_nexpect = cfg_nskip = 0;
	cfg_interval = 2;
	cfg_prepare_timeout = 3600;
	cfg_node_timeout = 900;
	cfg_final_delay = 60;
	cfg_remote_on = true;
	cfg_always_on = false;

	/* A node laid out the standard way (<node>/etc/ircd.conf, <node>/update/) needs no update.conf: the spool is
	 * <node>/update/spool and the coordinator is the one the program was built for. update.conf, when there,
	 * overrides both (the coordinator itself needs it for the list of nodes). */
	confpath(NULL, "../update/spool", path, sizeof path);
	if (stat(path, &st) == 0 && S_ISDIR(st.st_mode))
	{
		rb_strlcpy(cfg_spool, path, sizeof cfg_spool);
		rb_strlcpy(cfg_coord, CN_UPDATE_COORDINATOR, sizeof cfg_coord);
	}

	confpath(NULL, CNU_CONF, path, sizeof path);
	if ((f = fopen(path, "r")) == NULL)
		return;
	while (fgets(line, sizeof line, f) != NULL)
	{
		save = NULL;
		if ((key = strtok_r(line, " \t\r\n", &save)) == NULL || *key == '#')
			continue;
		if ((value = strtok_r(NULL, " \t\r\n", &save)) == NULL)
			continue;
		if (!strcmp(key, "remote_on"))
			cfg_remote_on = strcmp(value, "no") != 0;
		else if (!strcmp(key, "always_on"))
			cfg_always_on = !strcmp(value, "yes");
		else if (!strcmp(key, "spool"))
			rb_strlcpy(cfg_spool, value, sizeof cfg_spool);
		else if (!strcmp(key, "coordinator"))
			rb_strlcpy(cfg_coord, value, sizeof cfg_coord);
		else if (!strcmp(key, "first"))
			rb_strlcpy(cfg_first, value, sizeof cfg_first);
		else if (!strcmp(key, "expect") && cfg_nexpect < CNU_LIST)
			rb_strlcpy(cfg_expect[cfg_nexpect++], value, HOSTLEN + 1);
		else if (!strcmp(key, "skip") && cfg_nskip < CNU_LIST)
			rb_strlcpy(cfg_skip[cfg_nskip++], value, HOSTLEN + 1);
		else if (!strcmp(key, "interval") && atoi(value) > 0)
			cfg_interval = atoi(value);
		else if (!strcmp(key, "prepare_timeout") && atoi(value) > 0)
			cfg_prepare_timeout = atoi(value);
		else if (!strcmp(key, "node_timeout") && atoi(value) > 0)
			cfg_node_timeout = atoi(value);
		else if (!strcmp(key, "final_delay") && atoi(value) >= 0)
			cfg_final_delay = atoi(value);
		else
			ilog(L_MAIN, "cn_update: unknown line in %s: %s", CNU_CONF, key);
	}
	fclose(f);
}

/* the coordinator restarts too (it is last): the run lives on disk */
static void
save_state(void)
{
	char buf[CNU_NODES * (HOSTLEN + 16) + sizeof run_reason + 128];
	size_t used;
	int i;

	used = snprintf(buf, sizeof buf, "%d %s %s %ld\n", phase, run_version, run_id, (long)deadline);
	if (announced)
		used += snprintf(buf + used, sizeof buf - used, "+ announced\n");
	if (run_reason[0] != '\0')
		used += snprintf(buf + used, sizeof buf - used, "! %s\n", run_reason);
	for (i = 0; i < nnodes && used < sizeof buf; i++)
		used += snprintf(buf + used, sizeof buf - used, "%s %d\n", nodes[i].name, nodes[i].state);
	if (!spool_write(CNU_STATE, buf))
		cnu_note("cannot save the run state in %s", cfg_spool);
}

static void
load_state(void)
{
	char path[PATH_MAX], line[sizeof run_reason + 8], name[HOSTLEN + 1];
	long when;
	int p, s;
	FILE *f;

	phase = PH_IDLE;
	nnodes = 0;
	run_reason[0] = '\0';
	announced = false;
	if (cfg_spool[0] == '\0')
		return;
	confpath(cfg_spool, CNU_STATE, path, sizeof path);
	if ((f = fopen(path, "r")) == NULL)
		return;
	if (fgets(line, sizeof line, f) != NULL &&
	    sscanf(line, "%d %15s %15s %ld", &p, run_version, run_id, &when) == 4 &&
	    p >= PH_IDLE && p <= PH_ABORTED && valid_version(run_version) && valid_run(run_id))
	{
		phase = p;
		deadline = when;
		while (nnodes < CNU_NODES && fgets(line, sizeof line, f) != NULL)
			if (!strncmp(line, "+ ", 2))
				announced = true;
			else if (!strncmp(line, "! ", 2))
			{
				line[strcspn(line, "\r\n")] = '\0';
				rb_strlcpy(run_reason, line + 2, sizeof run_reason);
			}
			else if (sscanf(line, "%63s %d", name, &s) == 2 && s >= ND_WAIT && s <= ND_FAILED)
			{
				rb_strlcpy(nodes[nnodes].name, name, sizeof nodes[0].name);
				nodes[nnodes++].state = s;
			}
	}
	fclose(f);
}

/* ---- coordinator -------------------------------------------------------------------------------------------- */

/* to every user of the network, like NOTICE $$* */
static void
tell_users(const char *fmt, ...)
{
	char text[300];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(text, sizeof text, fmt, ap);
	va_end(ap);
	sendto_match_butone(NULL, &me, "*", MATCH_SERVER, "NOTICE $$* :%s", text);
}

static void
finish(int result, const char *why)
{
	if (announced)
	{
		if (result == PH_DONE)
			tell_users("*** Network upgrade to %s completed. Thanks for your patience!", run_version);
		else
			tell_users("*** Network upgrade stopped, no more server restarts for now.");
	}
	phase = result;
	rb_strlcpy(run_reason, why != NULL ? why : "", sizeof run_reason);
	save_state();
	cnu_note("upgrade to %s %s%s%s", run_version, phase_name[result], why != NULL ? ": " : "",
		 why != NULL ? why : "");
}

static struct cnu_node *
find_node(const char *name)
{
	int i;

	for (i = 0; i < nnodes; i++)
		if (!irccmp(nodes[i].name, name))
			return &nodes[i];
	return NULL;
}

static void
node_report(struct cnu_node *n, const char *state, const char *reason)
{
	char why[256];

	if (phase != PH_PREPARE && phase != PH_ROLL)
		return;
	if (!strcmp(state, "FAIL"))
	{
		n->state = ND_FAILED;
		snprintf(why, sizeof why, "%s: %.180s", n->name, reason);
		finish(PH_FAILED, why);
		return;
	}
	if (!strcmp(state, "CURRENT") && n->state != ND_DONE)
	{
		n->state = ND_DONE;
		cnu_note("%s is already on %s", n->name, run_version);
	}
	else if (!strcmp(state, "READY") && phase == PH_PREPARE && n->state == ND_WAIT)
	{
		n->state = ND_READY;
		cnu_note("%s is ready", n->name);
	}
	else if (!strcmp(state, "DONE") && n->state == ND_GOING)
	{
		n->state = ND_DONE;
		cnu_note("%s upgraded", n->name);
	}
	else
		return;
	save_state();
}

/* names of the listed servers that are not linked right now */
static const char *
missing_servers(void)
{
	static char out[256];
	size_t used = 0;
	int i;

	out[0] = '\0';
	for (i = 0; i < nnodes; i++)
		if (irccmp(nodes[i].name, me.name) && find_server(NULL, nodes[i].name) == NULL && used < sizeof out)
			used += snprintf(out + used, sizeof out - used, "%s%s", used ? " " : "", nodes[i].name);
	return out[0] != '\0' ? out : NULL;
}

static void
ask(struct cnu_node *n)
{
	char state[16], reason[200];

	if (irccmp(n->name, me.name))
		send_cmd(n->name, "ASK");
	else if (!is_on())
		node_report(n, "FAIL", "upgrades are off on this server");
	else if (agent_status(run_version, run_id, state, sizeof state, reason, sizeof reason))
		node_report(n, state, reason);
}

static void
coordinator_tick(void)
{
	char why[320];
	const char *gone;
	int i, waiting = 0;

	if (phase == PH_PREPARE)
	{
		for (i = 0; i < nnodes && phase == PH_PREPARE; i++)
			if (nodes[i].state == ND_WAIT)
			{
				waiting++;
				ask(&nodes[i]);
			}
		if (phase != PH_PREPARE)
			return;
		if (waiting == 0)
		{
			phase = PH_ROLL;
			deadline = rb_current_time() + cfg_node_timeout;
			save_state();
			cnu_note("every server is ready for %s: upgrading one at a time", run_version);
		}
		else if (rb_current_time() > deadline)
		{
			for (i = 0; i < nnodes; i++)
				if (nodes[i].state == ND_WAIT)
					break;
			snprintf(why, sizeof why, "no answer from %s, nothing was restarted", nodes[i].name);
			finish(PH_FAILED, why);
		}
		return;
	}

	if (phase != PH_ROLL)
		return;
	for (i = 0; i < nnodes && nodes[i].state == ND_DONE; i++)
		;
	if (i == nnodes)
	{
		/* let the servers relink and the people reconnect, or nobody sees the last notice */
		if (announced && rb_current_time() <= deadline)
		{
			if (missing_servers() != NULL)
				whole_since = 0;
			else if (whole_since == 0)
				whole_since = rb_current_time();
			if (whole_since == 0 || rb_current_time() - whole_since < cfg_final_delay)
				return;
		}
		finish(PH_DONE, NULL);
		return;
	}
	if (nodes[i].state == ND_GOING)
	{
		ask(&nodes[i]);
		if (phase == PH_ROLL && nodes[i].state == ND_GOING && rb_current_time() > deadline)
		{
			snprintf(why, sizeof why, "%s did not report back in time", nodes[i].name);
			finish(PH_FAILED, why);
		}
		else if (phase == PH_ROLL && nodes[i].state == ND_DONE)
		{
			deadline = rb_current_time() + cfg_node_timeout;
			save_state();
		}
		return;
	}
	/* the previous one is done: wait until the network is whole again before touching the next */
	if ((gone = missing_servers()) != NULL)
	{
		if (rb_current_time() > deadline)
		{
			snprintf(why, sizeof why, "still split: %s", gone);
			finish(PH_FAILED, why);
		}
		return;
	}
	if (!announced)
	{
		announced = true;
		tell_users("*** Network upgrade to %s is starting: servers restart one at a time. If you get disconnected, just reconnect in a moment.",
			   run_version);
	}
	nodes[i].state = ND_GOING;
	deadline = rb_current_time() + cfg_node_timeout;
	save_state();
	cnu_note("upgrading %s now", nodes[i].name);
	if (irccmp(nodes[i].name, me.name))
		send_cmd(nodes[i].name, "GO");
	else
	{
		sendto_realops_snomask(SNO_GENERAL, L_ALL, "cn_update: this server restarts for the upgrade");
		request("apply", run_version, run_id);
	}
}

static void
cnu_tick(void *unused)
{
	char beat[64];
	rb_dlink_node *ptr;
	bool linked = false;

	if (cfg_spool[0] == '\0')
		return;
	armed_expiry_note();
	if (am_coordinator())
	{
		RB_DLINK_FOREACH(ptr, global_serv_list.head)
		{
			struct Client *s = ptr->data;

			if (!IsMe(s) && !(s->flags & FLAGS_SERVICE))
				linked = true;
		}
	}
	else
		linked = find_server(NULL, cfg_coord) != NULL;
	snprintf(beat, sizeof beat, "%s %s\n", my_build(), linked ? "linked" : "alone");
	(void) spool_write("heartbeat", beat);

	if (am_coordinator())
		coordinator_tick();
}

static bool
is_skipped(struct Client *s)
{
	int i;

	if (s->flags & FLAGS_SERVICE)
		return true;
	for (i = 0; i < cfg_nskip; i++)
		if (!irccmp(cfg_skip[i], s->name))
			return true;
	return false;
}

static int
upgrade_before(const void *a, const void *b)
{
	struct Client *x = *(struct Client * const *)a, *y = *(struct Client * const *)b;
	int xf = !irccmp(x->name, cfg_first), yf = !irccmp(y->name, cfg_first);
	unsigned long xu, yu;

	if (IsMe(x) != IsMe(y))
		return IsMe(x) ? 1 : -1;
	if (xf != yf)
		return yf - xf;
	if (x->hopcount != y->hopcount)
		return y->hopcount - x->hopcount;
	xu = rb_dlink_list_length(&x->serv->users);
	yu = rb_dlink_list_length(&y->serv->users);
	if (xu != yu)
		return xu < yu ? -1 : 1;
	return irccmp(x->name, y->name);
}

static void
start_run(struct Client *source_p, const char *version)
{
	struct Client *list[CNU_NODES];
	rb_dlink_node *ptr;
	int i, n = 0;

	if (!valid_version(version))
	{
		sendto_one_notice(source_p, ":UPDATE: that is not a version number (x.y.z)");
		return;
	}
	if (!is_on())
	{
		sendto_one_notice(source_p, ":UPDATE: upgrades are off here, UPDATE ON first");
		return;
	}
	if (phase == PH_PREPARE || phase == PH_ROLL)
	{
		sendto_one_notice(source_p, ":UPDATE: a run for %s is already %s", run_version, phase_name[phase]);
		return;
	}
	for (i = 0; i < cfg_nexpect; i++)
		if (irccmp(cfg_expect[i], me.name) && find_server(NULL, cfg_expect[i]) == NULL)
		{
			sendto_one_notice(source_p, ":UPDATE: %s is expected but not linked, not starting", cfg_expect[i]);
			return;
		}
	RB_DLINK_FOREACH(ptr, global_serv_list.head)
	{
		struct Client *s = ptr->data;

		if (is_skipped(s))
			continue;
		if (n == CNU_NODES)
		{
			sendto_one_notice(source_p, ":UPDATE: too many servers");
			return;
		}
		list[n++] = s;
	}
	qsort(list, n, sizeof list[0], upgrade_before);

	rb_strlcpy(run_version, version, sizeof run_version);
	snprintf(run_id, sizeof run_id, "%ld", (long)rb_current_time());
	for (i = 0; i < n; i++)
	{
		rb_strlcpy(nodes[i].name, list[i]->name, sizeof nodes[0].name);
		nodes[i].state = ND_WAIT;
	}
	nnodes = n;
	phase = PH_PREPARE;
	run_reason[0] = '\0';
	announced = false;
	whole_since = 0;
	deadline = rb_current_time() + cfg_prepare_timeout;
	save_state();
	cnu_note("%s started an upgrade to %s on %d servers: preparing, nothing restarts yet",
		 source_p->name, version, n);
	for (i = 0; i < n; i++)
		if (irccmp(nodes[i].name, me.name))
			send_cmd(nodes[i].name, "PREPARE");
		else
			request("prepare", run_version, run_id);
}

static void
abort_run(struct Client *source_p)
{
	if (phase == PH_PREPARE || phase == PH_ROLL)
	{
		cnu_note("%s asked to abort: no more servers will be touched", source_p->name);
		finish(PH_ABORTED, NULL);
	}
	else
		sendto_one_notice(source_p, ":UPDATE: nothing is running");
}

/* a server of the network as update.conf knows it (expect or skip): the opers of any other server cannot start a run */
static bool
known_server(struct Client *server_p)
{
	int i;

	if (server_p == NULL)
		return false;
	for (i = 0; i < cfg_nexpect; i++)
		if (!irccmp(cfg_expect[i], server_p->name))
			return true;
	return is_skipped(server_p);
}

/* the agent's cron job reopens serve.lock every minute, so its age says whether the agent is alive on this node */
static void
agent_seen_note(char *buf, size_t len)
{
	char path[PATH_MAX];
	struct stat st;
	long age;

	snprintf(path, sizeof path, "%s/serve.lock", cfg_spool);
	if (stat(path, &st) != 0)
	{
		rb_strlcpy(buf, ", agent NOT seen", len);
		return;
	}
	age = (long)(rb_current_time() - st.st_mtime);
	if (age < 0)
		age = 0;
	if (age > 150)
		snprintf(buf, len, ", agent NOT seen for %ld minutes", age / 60);
	else
		snprintf(buf, len, ", agent seen %lds ago", age);
}

/* who = "this server" for the local oper, the server name for an answer that goes back across the network */
static void
report_status(struct Client *source_p, const char *who)
{
	char agent[64];
	int i;

	if (cfg_spool[0] == '\0' || cfg_coord[0] == '\0')
	{
		sendto_one_notice(source_p, ":UPDATE: %s: not configured here (%s)", who, CNU_CONF);
		return;
	}
	agent_seen_note(agent, sizeof agent);
	if (cfg_always_on)
		sendto_one_notice(source_p, ":UPDATE: %s (build %s) is always on%s", who, my_build(), agent);
	else
	{
		time_t until = armed_until();

		if (until != 0)
		{
			char by[96];

			armed_by(by, sizeof by);
			sendto_one_notice(source_p, ":UPDATE: %s (build %s) is on for %ld more minutes%s%s%s", who, my_build(),
					  (long)(until - rb_current_time()) / 60,
					  by[0] != '\0' ? ", switched on by " : "", by, agent);
		}
		else
			sendto_one_notice(source_p, ":UPDATE: %s (build %s) is off%s", who, my_build(), agent);
	}
	if (am_coordinator() && phase != PH_IDLE)
	{
		sendto_one_notice(source_p, ":UPDATE: %s, %s%s%s", run_version, phase_name[phase],
				  run_reason[0] != '\0' ? ": " : "", run_reason);
		for (i = 0; i < nnodes; i++)
			sendto_one_notice(source_p, ":UPDATE:  %2d. %s: %s", i + 1, nodes[i].name,
					  node_name[nodes[i].state]);
	}
}

static void
mo_update(struct MsgBuf *msgbuf_p, struct Client *client_p, struct Client *source_p, int parc, const char *parv[])
{
	int i;

	if (!HasPrivilege(source_p, "oper:update"))
	{
		sendto_one(source_p, form_str(ERR_NOPRIVS), me.name, source_p->name, "update");
		return;
	}
	if (!irccmp(parv[1], "ON") || !irccmp(parv[1], "OFF"))
	{
		bool on = !irccmp(parv[1], "ON");
		int next = 2, hours = 0;
		const char *mask;

		if (on)
		{
			hours = CNU_ON_HOURS;
			if (parc > next && IsDigit(*parv[next]) && strchr(parv[next], '.') == NULL && atoi(parv[next]) > 0)
				hours = atoi(parv[next++]);
		}
		mask = parc > next ? parv[next] : NULL;
		if (mask != NULL)
		{
			sendto_match_servs(source_p, mask, CAP_ENCAP, NOCAPS, "ENCAP %s CNUPDATE SWITCH %d -", mask, hours);
			if (!match(mask, me.name))
				return;
		}
		if (cfg_spool[0] == '\0')
			sendto_one_notice(source_p, ":UPDATE: not configured here (%s)", CNU_CONF);
		else
			set_switch(source_p, hours);
		return;
	}
	if (!irccmp(parv[1], "STATUS"))
	{
		const char *mask = parc > 2 ? parv[2] : NULL;

		/* with a server mask every matching server answers, this one too (UPDATE STATUS *) */
		if (mask != NULL)
		{
			sendto_match_servs(source_p, mask, CAP_ENCAP, NOCAPS, "ENCAP %s CNUPDATE STATUS - -", mask);
			if (!match(mask, me.name))
				return;
		}
		report_status(source_p, mask != NULL ? me.name : "this server");
		return;
	}
	if (cfg_spool[0] == '\0' || cfg_coord[0] == '\0')
	{
		sendto_one_notice(source_p, ":UPDATE: not configured here (%s)", CNU_CONF);
		return;
	}
	if (!am_coordinator())
	{
		/* START and ABORT can be given on any server: the coordinator is asked, and it answers the oper itself */
		bool start = !irccmp(parv[1], "START") && parc > 2, abort = !irccmp(parv[1], "ABORT");

		if (!start && !abort)
		{
			sendto_one_notice(source_p, ":Syntax: UPDATE ON [hours] [server] | OFF [server] | STATUS [server] | START <x.y.z> | ABORT");
			return;
		}
		if (start && !valid_version(parv[2]))
		{
			sendto_one_notice(source_p, ":UPDATE: that is not a version number (x.y.z)");
			return;
		}
		if (find_server(NULL, cfg_coord) == NULL)
		{
			sendto_one_notice(source_p, ":UPDATE: %s is not linked, nothing was sent", cfg_coord);
			return;
		}
		sendto_match_servs(source_p, cfg_coord, CAP_ENCAP, NOCAPS, "ENCAP %s CNUPDATE %s %s -", cfg_coord,
				   start ? "START" : "ABORT", start ? parv[2] : "-");
		sendto_one_notice(source_p, ":UPDATE: asked %s to %s, its answer follows", cfg_coord,
				  start ? "start the run" : "abort the run");
		return;
	}
	if (!irccmp(parv[1], "START") && parc > 2)
		start_run(source_p, parv[2]);
	else if (!irccmp(parv[1], "ABORT"))
		abort_run(source_p);
	else
		sendto_one_notice(source_p, ":Syntax: UPDATE ON [hours] [server] | OFF [server] | STATUS [server] | START <x.y.z> | ABORT");
}

/* ---- server to server --------------------------------------------------------------------------------------- */

static void
me_cnupdate(struct MsgBuf *msgbuf_p, struct Client *client_p, struct Client *source_p, int parc, const char *parv[])
{
	const char *sub = parv[1], *version = parv[2], *run = parv[3];
	char state[16], reason[200];

	/* a read-only question from an oper elsewhere: answered even where update.conf is missing, so nobody has to guess */
	if (!strcmp(sub, "STATUS"))
	{
		if (IsPerson(source_p) && IsOper(source_p) && HasPrivilege(source_p, "oper:update"))
			report_status(source_p, me.name);
		return;
	}
	if (cfg_spool[0] == '\0')
		return;

	if (!strcmp(sub, "SWITCH"))
	{
		/* from an oper on another server, as with a remote REHASH; the privilege is checked here too */
		if (!IsPerson(source_p) || !IsOper(source_p) || !HasPrivilege(source_p, "oper:update"))
			return;
		if (!cfg_remote_on)
		{
			cnu_note("%s tried to switch %s from outside: this server has remote_on no", source_p->name, me.name);
			sendto_one_notice(source_p, ":UPDATE: %s only accepts ON/OFF from its own opers", me.name);
			return;
		}
		set_switch(source_p, atoi(version));
		return;
	}

	if (!strcmp(sub, "START") || !strcmp(sub, "ABORT"))
	{
		/* an oper on another server asks the coordinator; the privilege is checked here, and the server must be one
		 * that update.conf lists. Anything else is dropped without an answer. */
		if (!am_coordinator() || !IsPerson(source_p) || !IsOper(source_p) || !HasPrivilege(source_p, "oper:update"))
			return;
		if (!known_server(source_p->servptr))
		{
			cnu_note("%s asked for %s from %s, which update.conf does not list: ignored", source_p->name, sub,
				 source_p->servptr != NULL ? source_p->servptr->name : "?");
			return;
		}
		if (cfg_coord[0] == '\0')
			return;
		if (!strcmp(sub, "START"))
			start_run(source_p, version);
		else
			abort_run(source_p);
		return;
	}

	if (!IsServer(source_p) || !valid_version(version) || !valid_run(run))
		return;

	if (!strcmp(sub, "STATE"))
	{
		struct cnu_node *n;

		if (!am_coordinator() || parc < 5 || strcmp(version, run_version) || strcmp(run, run_id))
			return;
		if ((n = find_node(source_p->name)) != NULL)
			node_report(n, parv[4], parc > 5 ? parv[5] : "");
		return;
	}

	if (irccmp(source_p->name, cfg_coord))
	{
		cnu_note("CNUPDATE %s from %s ignored: not the coordinator", sub, source_p->name);
		return;
	}
	if (!is_on())
	{
		if (!strcmp(sub, "ASK"))
			sendto_match_servs(&me, cfg_coord, CAP_ENCAP, NOCAPS,
					   "ENCAP %s CNUPDATE STATE %s %s FAIL :upgrades are off on this server",
					   cfg_coord, version, run);
		return;
	}
	if (!strcmp(sub, "PREPARE"))
		request("prepare", version, run);
	else if (!strcmp(sub, "GO"))
	{
		sendto_realops_snomask(SNO_GENERAL, L_ALL, "cn_update: this server restarts for the upgrade");
		request("apply", version, run);
	}
	else if (!strcmp(sub, "ASK") && agent_status(version, run, state, sizeof state, reason, sizeof reason))
		sendto_match_servs(&me, cfg_coord, CAP_ENCAP, NOCAPS, "ENCAP %s CNUPDATE STATE %s %s %s :%s",
				   cfg_coord, version, run, state, reason);
}

/* ---- module ------------------------------------------------------------------------------------------------- */

static void
cnu_start_timer(void)
{
	if (cnu_ev != NULL)
		rb_event_delete(cnu_ev);
	cnu_ev = rb_event_add("cn_update_tick", cnu_tick, NULL, cfg_interval);
}

static void
cnu_conf_hook(void *unused)
{
	load_conf();
	load_state();
	cnu_start_timer();
}

mapi_hfn_list_av1 cnu_hfnlist[] = {
	{ "conf_read_end", cnu_conf_hook },
	{ NULL, NULL }
};

static int
modinit(void)
{
	cnu_conf_hook(NULL);
	return 0;
}

static void
moddeinit(void)
{
	if (cnu_ev != NULL)
		rb_event_delete(cnu_ev);
	cnu_ev = NULL;
}

DECLARE_MODULE_AV2(cn_update, modinit, moddeinit, cnu_clist, NULL, cnu_hfnlist, NULL, NULL, cnu_desc);
