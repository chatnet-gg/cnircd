/*
 * Solanum: a slightly advanced ircd
 * cn_clone_except.c: per-host connection limit exceptions pushed by services
 *
 * A services pseudo-client keeps the list of hosts that may exceed the normal
 * per-host connection limit and sends it to the servers with ENCAP:
 *
 *     :<client> ENCAP * CLONEEXCEPT ADD <host> <max> [<by>]
 *     :<client> ENCAP * CLONEEXCEPT DEL <host>
 *     :<client> ENCAP * CLONEEXCEPT SYNCSTART   (full resend, e.g. after a burst)
 *     :<client> ENCAP * CLONEEXCEPT SYNCEND     (entries not re-added are dropped)
 *
 * The module keeps the list in memory and writes exempt-cw.conf next to the running ircd.conf with one
 * class per distinct limit and one auth{} per host, then rehashes. The file is
 * only rewritten, and a rehash only requested, when its content changes, so a
 * full resync at every burst is harmless.
 *
 * Runtime auth items cannot be used instead: find_conf_by_address()
 * (ircd/hostmask.c) picks the item with the highest precedence, a counter that
 * decrements on every add, so an item added at runtime always loses against the
 * auth{} blocks read from ircd.conf. ircd.conf therefore has to include the
 * generated file before its generic auth{} blocks (earlier = higher
 * precedence):
 *
 *     .include "exempt-cw.conf"
 *
 * The file stays on disk, so a restarted server keeps its exceptions while
 * services are down.
 *
 * Oper command: CLONEEXCEPT LIST shows what this server has loaded.
 */

#include "stdinc.h"
#include <fcntl.h>
#include "modules.h"
#include "client.h"
#include "ircd.h"
#include "send.h"
#include "msg.h"
#include "parse.h"
#include "numeric.h"
#include "s_conf.h"
#include "s_newconf.h"
#include "defaults.h"
#include "rb_event.h"

static const char cwx_desc[] =
	"Applies per-host connection limit exceptions pushed by services (ENCAP CLONEEXCEPT -> exempt-cw.conf + rehash).";

#define CWX_FILE      "exempt-cw.conf"
#define CWX_HOSTMAX   64
#define CWX_BYMAX     32
#define CWX_LIMIT_MAX 1000
#define CWX_FILEBUF   (256 * 1024)

struct cwx_entry
{
	rb_dlink_node node;
	char host[CWX_HOSTMAX];
	char by[CWX_BYMAX];
	int max;
	bool touched;
};

static rb_dlink_list cwx_list;
static bool cwx_sync_active = false;
static struct ev_entry *cwx_commit_ev = NULL;

static void me_cloneexcept(struct MsgBuf *, struct Client *, struct Client *, int, const char **);
static void mo_cloneexcept(struct MsgBuf *, struct Client *, struct Client *, int, const char **);

struct Message cloneexcept_msgtab = {
	"CLONEEXCEPT", 0, 0, 0, 0,
	{mg_ignore, mg_not_oper, mg_ignore, mg_ignore, {me_cloneexcept, 2}, {mo_cloneexcept, 2}}
};

mapi_clist_av1 cwx_clist[] = { &cloneexcept_msgtab, NULL };

static void cwx_load_state(void);
static void cwx_free_all(void);

static void cwx_ensure_file(void);

static int
modinit(void)
{
	cwx_ensure_file();
	cwx_load_state();
	return 0;
}

static void
moddeinit(void)
{
	if (cwx_commit_ev != NULL)
	{
		rb_event_delete(cwx_commit_ev);
		cwx_commit_ev = NULL;
	}
	cwx_free_all();
}

DECLARE_MODULE_AV2(cn_clone_except, modinit, moddeinit, cwx_clist, NULL, NULL, NULL, NULL, cwx_desc);

/* The host goes straight into a config file: allow only plain host/IP/mask characters. */
static bool
cwx_valid_host(const char *host)
{
	size_t len = strlen(host);

	if (len == 0 || len >= CWX_HOSTMAX)
		return false;

	/* the generated file keeps the host in a comment too: this would end it early or nest another */
	if (strstr(host, "*/") != NULL || strstr(host, "/*") != NULL)
		return false;

	for (; *host != '\0'; host++)
	{
		if (!(isalnum((unsigned char)*host) || *host == '.' || *host == ':' || *host == '-' ||
		      *host == '_' || *host == '*' || *host == '?' || *host == '/'))
			return false;
	}

	return true;
}

static bool
cwx_valid_by(const char *by)
{
	if (strlen(by) >= CWX_BYMAX)
		return false;

	for (; *by != '\0'; by++)
		if (!(isalnum((unsigned char)*by) || *by == '-' || *by == '_' || *by == '.' || *by == '[' || *by == ']'))
			return false;

	return true;
}

static struct cwx_entry *
cwx_find(const char *host)
{
	rb_dlink_node *ptr;

	RB_DLINK_FOREACH(ptr, cwx_list.head)
	{
		struct cwx_entry *entry = ptr->data;

		if (!irccmp(entry->host, host))
			return entry;
	}

	return NULL;
}

static void
cwx_remove(struct cwx_entry *entry)
{
	rb_dlinkDelete(&entry->node, &cwx_list);
	rb_free(entry);
}

static void
cwx_free_all(void)
{
	rb_dlink_node *ptr, *next;

	RB_DLINK_FOREACH_SAFE(ptr, next, cwx_list.head)
		cwx_remove(ptr->data);
}

/* Directory of the running ircd.conf (e.g. etc-live): the plan and the generated file live next to the live config,
 * whatever prefix this build was installed with. */
static void
cwx_confdir(char *buf, size_t len)
{
	const char *cf = ConfigFileEntry.configfile;
	const char *slash = cf != NULL ? strrchr(cf, '/') : NULL;

	if (slash == NULL)
		rb_strlcpy(buf, ircd_paths[IRCD_PATH_ETC], len);
	else
	{
		size_t n = (size_t)(slash - cf) < len - 1 ? (size_t)(slash - cf) : len - 1;

		memcpy(buf, cf, n);
		buf[n] = '\0';
	}
}

static void
cwx_path(char *buf, size_t len)
{
	char dir[PATH_MAX];

	cwx_confdir(dir, sizeof dir);
	snprintf(buf, len, "%s/%s", dir, CWX_FILE);
}

/* The server's ircd.conf .includes this file. The standard loads this module before that line is read, so an empty file
 * is created here when it is missing: a new server then starts without a manual step. Never touches an existing one. */
static void
cwx_ensure_file(void)
{
	char path[PATH_MAX];
	int fd;

	cwx_path(path, sizeof path);
	if ((fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0640)) >= 0)
		close(fd);
}

static bool
cwx_has_max(int max)
{
	rb_dlink_node *ptr;

	RB_DLINK_FOREACH(ptr, cwx_list.head)
		if (((const struct cwx_entry *)ptr->data)->max == max)
			return true;

	return false;
}

/* Render the file content. The "CWX" comment lines are the state read back at load. */
static size_t
cwx_render(char *buf, size_t size)
{
	rb_dlink_node *ptr;
	size_t n = 0;

	n += snprintf(buf + n, size - n,
		"/* generated by cn_clone_except -- do not edit: the source of truth is the services exception list */\n");

	RB_DLINK_FOREACH(ptr, cwx_list.head)
	{
		const struct cwx_entry *entry = ptr->data;

		if (n + 1024 >= size)
			break;
		n += snprintf(buf + n, size - n, "/* CWX %s %d %s */\n", entry->host, entry->max,
				entry->by[0] != '\0' ? entry->by : "-");
	}

	/* One class per distinct max; same shape as the "users" class, only the per-host limits change. */
	for (int max = 1; max <= CWX_LIMIT_MAX; max++)
	{
		if (!cwx_has_max(max) || n + 1024 >= size)
			continue;

		n += snprintf(buf + n, size - n,
			"class \"cwx-%d\" {\n\tping_time = 2 minutes;\n\tnumber_per_ident = %d;\n"
			"\tnumber_per_ip = %d;\n\tnumber_per_ip_global = %d;\n"
			"\tcidr_ipv4_bitlen = 24;\n\tcidr_ipv6_bitlen = 64;\n\tnumber_per_cidr = 200;\n"
			"\tmax_number = 3000;\n\tsendq = 400 kbytes;\n};\n",
			max, max, max, max);
	}

	RB_DLINK_FOREACH(ptr, cwx_list.head)
	{
		const struct cwx_entry *entry = ptr->data;

		if (n + 512 >= size)
			break;
		n += snprintf(buf + n, size - n,
			"auth {\n\tuser = \"*@%s\";\n\tclass = \"cwx-%d\";\n};\n", entry->host, entry->max);
	}

	return n;
}

/* Returns true if the file on disk already has exactly this content. */
static bool
cwx_file_matches(const char *path, const char *content, size_t len)
{
	FILE *f = fopen(path, "r");
	char *cur;
	size_t got;
	bool same;

	if (f == NULL)
		return false;

	cur = rb_malloc(len + 2);
	got = fread(cur, 1, len + 1, f);
	fclose(f);
	same = (got == len && memcmp(cur, content, len) == 0);
	rb_free(cur);

	return same;
}

/* Runs once, 2s after the last change: write the file if it differs, then rehash. */
static void
cwx_commit(void *unused)
{
	char path[PATH_MAX], tmp[PATH_MAX];
	char *buf;
	size_t len;
	FILE *f;

	(void) unused;
	cwx_commit_ev = NULL;

	buf = rb_malloc(CWX_FILEBUF);
	len = cwx_render(buf, CWX_FILEBUF);
	cwx_path(path, sizeof path);

	if (cwx_file_matches(path, buf, len))
	{
		rb_free(buf);
		return;
	}

	snprintf(tmp, sizeof tmp, "%s.tmp", path);
	f = fopen(tmp, "w");
	if (f == NULL || fwrite(buf, 1, len, f) != len || fclose(f) != 0 || rename(tmp, path) != 0)
	{
		sendto_realops_snomask(SNO_GENERAL, L_ALL, "cn_clone_except: cannot write %s", path);
		rb_free(buf);
		return;
	}
	rb_free(buf);

	sendto_realops_snomask(SNO_GENERAL, L_ALL,
		"cn_clone_except: exemption list changed (%d entries), rehashing", (int) rb_dlink_list_length(&cwx_list));
	rehash(false);
}

static void
cwx_schedule(void)
{
	if (cwx_commit_ev == NULL)
		cwx_commit_ev = rb_event_addonce("cn_clone_except_commit", cwx_commit, NULL, 2);
}

static void
cwx_add(const char *host, int max, const char *by)
{
	struct cwx_entry *entry = cwx_find(host);

	if (entry == NULL)
	{
		entry = rb_malloc(sizeof *entry);
		rb_strlcpy(entry->host, host, sizeof entry->host);
		rb_dlinkAddTail(entry, &entry->node, &cwx_list);
	}
	entry->max = max;
	entry->touched = true;
	rb_strlcpy(entry->by, by, sizeof entry->by);
}

/* Read back our own "CWX" lines so a restarted server knows what it loaded. */
static void
cwx_load_state(void)
{
	char path[PATH_MAX], line[512];
	FILE *f;

	cwx_path(path, sizeof path);
	f = fopen(path, "r");
	if (f == NULL)
		return;

	while (fgets(line, sizeof line, f) != NULL)
	{
		char *save = NULL, *host, *maxstr, *by;
		int max;

		if (strncmp(line, "/* CWX ", 7) != 0)       /* no sscanf: its C23 variant needs glibc >= 2.38 */
			continue;
		host = strtok_r(line + 7, " \t\r\n", &save);
		maxstr = host != NULL ? strtok_r(NULL, " \t\r\n", &save) : NULL;
		by = maxstr != NULL ? strtok_r(NULL, " \t\r\n", &save) : NULL;
		if (host == NULL || maxstr == NULL || by == NULL)
			continue;
		max = atoi(maxstr);
		if (cwx_valid_host(host) && max >= 1 && max <= CWX_LIMIT_MAX && cwx_valid_by(by))
			cwx_add(host, max, !strcmp(by, "-") ? "" : by);
	}
	fclose(f);
}

/*
 * me_cloneexcept: from services (or a server) via ENCAP
 * parv[1] = ADD|DEL|SYNCSTART|SYNCEND, parv[2] = host, parv[3] = max, parv[4] = by
 */
static void
me_cloneexcept(struct MsgBuf *msgbuf_p, struct Client *client_p, struct Client *source_p,
		int parc, const char *parv[])
{
	rb_dlink_node *ptr, *next;
	const char *cmd = parv[1];

	if (!IsServer(source_p) && !IsService(source_p))
		return;

	if (!irccmp(cmd, "ADD") && parc >= 4)
	{
		int max = atoi(parv[3]);
		const char *by = (parc >= 5 && cwx_valid_by(parv[4])) ? parv[4] : "";

		if (!cwx_valid_host(parv[2]) || max < 1 || max > CWX_LIMIT_MAX)
			return;
		cwx_add(parv[2], max, by);
		if (!cwx_sync_active)
			cwx_schedule();
	}
	else if (!irccmp(cmd, "DEL") && parc >= 3)
	{
		struct cwx_entry *entry = cwx_find(parv[2]);

		if (entry != NULL)
		{
			cwx_remove(entry);
			cwx_schedule();
		}
	}
	else if (!irccmp(cmd, "SYNCSTART"))
	{
		cwx_sync_active = true;
		RB_DLINK_FOREACH(ptr, cwx_list.head)
			((struct cwx_entry *)ptr->data)->touched = false;
	}
	else if (!irccmp(cmd, "SYNCEND"))
	{
		if (!cwx_sync_active)
			return;
		RB_DLINK_FOREACH_SAFE(ptr, next, cwx_list.head)
			if (!((struct cwx_entry *)ptr->data)->touched)
				cwx_remove(ptr->data);
		cwx_sync_active = false;
		cwx_schedule();
	}
}

/* Oper view: what this server has loaded, to compare with the list held by services. */
static void
mo_cloneexcept(struct MsgBuf *msgbuf_p, struct Client *client_p, struct Client *source_p,
		int parc, const char *parv[])
{
	rb_dlink_node *ptr;
	int i = 0;

	if (irccmp(parv[1], "LIST"))
	{
		sendto_one_notice(source_p, ":Syntax: CLONEEXCEPT LIST");
		return;
	}

	RB_DLINK_FOREACH(ptr, cwx_list.head)
	{
		const struct cwx_entry *entry = ptr->data;

		i++;
		sendto_one_notice(source_p, ":CLONEEXCEPT %d: %s max %d (by %s)", i, entry->host, entry->max,
				entry->by[0] != '\0' ? entry->by : "-");
	}

	sendto_one_notice(source_p, ":CLONEEXCEPT: %d entries loaded on %s", i, me.name);
}
