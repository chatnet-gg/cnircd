/*
 * cn_opmreport.c: report DNSBL rejects into a channel and answer a small
 * set of oper commands there, same spirit as HOPM's in-channel "!all"
 * commands, but built into cnircd itself -- no separate bot/process, no
 * extra service to remember when a new leaf links.
 *
 *   In CNS_CHANNEL, an oper may type:
 *     !all stats            -- per-DNSBL hit counts since this server started
 *     !all check <ip>       -- check one IP against every configured DNSBL now
 *     !all fdstat           -- how many fds this server is using
 *     !all help             -- list the commands
 *
 *   !all talks to every server in the channel at once (each one runs this
 *   same module and answers on its own, same as asking all HOPM instances
 *   in a shared channel). To talk to just one, use its short name instead
 *   of "all" -- e.g. "!london stats" only gets an answer from the server
 *   whose name starts with "London." (case-insensitive, first label of
 *   serverinfo::name up to the first dot). Same idea as addressing HOPM by
 *   its own nick instead of "!all".
 *
 * Every DNSBL reject (the dnsbl_reject hook) is announced in the channel as a
 * NOTICE from the server itself, no pseudo-client involved. Rejects and
 * replies go to the channel ops only, network-wide: op the staff who should
 * see them.
 */

#include "stdinc.h"
#include "modules.h"
#include "hook.h"
#include "channel.h"
#include "client.h"
#include "ircd.h"
#include "send.h"
#include "hash.h"
#include "match.h"
#include "s_conf.h"
#include "authproc.h"

#define CNS_CHANNEL "#opm-reports"

static const char cn_opmreport_desc[] = "Reports DNSBL rejects into a channel and answers oper commands there (CHECK/STATS equivalent to HOPM).";

static void h_cn_opmreport_dnsbl_reject(void *vdata);
static void h_cn_opmreport_dnsbl_check_result(void *vdata);
static void h_cn_opmreport_privmsg_channel(void *vdata);

mapi_hfn_list_av1 cn_opmreport_hfnlist[] = {
	{ "dnsbl_reject", h_cn_opmreport_dnsbl_reject },
	{ "dnsbl_check_result", h_cn_opmreport_dnsbl_check_result },
	{ "privmsg_channel", h_cn_opmreport_privmsg_channel },
	{ NULL, NULL }
};

DECLARE_MODULE_AV2(cn_opmreport, NULL, NULL, NULL, NULL, cn_opmreport_hfnlist, NULL, NULL, cn_opmreport_desc);

/* one line to the channel ops of CNS_CHANNEL, on every server: these lines
 * carry user addresses, so ordinary members must not see them */
static void
report(struct Channel *chptr, const char *pattern, ...)
{
	char buf[BUFSIZE];
	va_list args;

	va_start(args, pattern);
	vsnprintf(buf, sizeof(buf), pattern, args);
	va_end(args);

	sendto_channel_flags(NULL, ONLY_CHANOPS, &me, chptr, "NOTICE @%s :%s",
		chptr->chname, buf);
}

static void
h_cn_opmreport_dnsbl_reject(void *vdata)
{
	hook_data_dnsbl_reject *hdata = vdata;
	struct Client *source_p = hdata->client_p;
	struct Channel *chptr = find_channel(CNS_CHANNEL);

	if (chptr == NULL)
		return;	/* nobody is watching, nothing to do */

	report(chptr, "DNSBL %s: %s (%s@%s) [%s]",
		hdata->dnsbl_name, source_p->name, source_p->username, source_p->host,
		IsIPSpoof(source_p) ? "255.255.255.255" : source_p->sockhost);
}

static void
cmd_stats(struct Client *source_p, struct Channel *chptr)
{
	if (dnsbl_stats == NULL)
	{
		report(chptr, "No DNSBL hits recorded since this server started.");
		return;
	}

	rb_dictionary_iter iter;
	struct DNSBLEntry *entry;
	RB_DICTIONARY_FOREACH(entry, &iter, dnsbl_stats)
	{
		report(chptr, "%s: %u hit%s",
			entry->host, entry->hits, entry->hits == 1 ? "" : "s");
	}
}

static void
cmd_check(struct Client *source_p, struct Channel *chptr, const char *ip)
{
	if (EmptyString(ip))
	{
		report(chptr, "Usage: !all check <ip>");
		return;
	}

	report(chptr, "Checking %s against every configured DNSBL...",
		ip);
	authd_manual_dnsbl_check(ip);
}

static void
cmd_fdstat(struct Client *source_p, struct Channel *chptr)
{
	report(chptr, "fds in use: %d / %d",
		rb_getnumfd(), rb_getmaxconnect());
}

static void
cmd_help(struct Client *source_p, struct Channel *chptr)
{
	report(chptr, "!all stats | !all check <ip> | !all fdstat | !all help");
}

static void
h_cn_opmreport_dnsbl_check_result(void *vdata)
{
	hook_data_dnsbl_check_result *hdata = vdata;
	struct Channel *chptr = find_channel(CNS_CHANNEL);

	if (chptr == NULL)
		return;

	if (hdata->dnsbl_name == NULL)
	{
		if (hdata->bad_ip)
			report(chptr, "%s is not a valid IP.",
				hdata->ip);
		else if (hdata->no_dnsbl_configured)
			report(chptr, "No DNSBL on this server covers that address family.");
		else
			report(chptr, "%s: check done.",
				hdata->ip);
		return;
	}

	report(chptr, "%s vs %s: %s",
		hdata->ip, hdata->dnsbl_name, hdata->hit ? "HIT" : "clean");
}

/* true if "target" (the word right after "!") is "all" or matches this
 * server's own short name -- the first label of serverinfo::name, e.g.
 * "london" for "London.UK.EU.ChatNet.Gg" */
static bool
target_is_us(const char *target)
{
	char shortname[HOSTLEN];
	size_t i;

	if (!rb_strcasecmp(target, "all"))
		return true;

	for (i = 0; i < sizeof(shortname) - 1 && me.name[i] != '\0' && me.name[i] != '.'; i++)
		shortname[i] = me.name[i];
	shortname[i] = '\0';

	return !rb_strcasecmp(target, shortname);
}

static void
h_cn_opmreport_privmsg_channel(void *vdata)
{
	hook_data_privmsg_channel *hdata = vdata;
	struct Client *source_p = hdata->source_p;
	struct Channel *chptr = hdata->chptr;
	const char *text = hdata->text;
	char target[HOSTLEN];
	char param[32];
	size_t i;

	if (hdata->approved != 0)
		return;
	if (irccmp(chptr->chname, CNS_CHANNEL) != 0)
		return;
	if (!IsOper(source_p))
		return;
	if (*text != '!')
		return;

	text++;
	for (i = 0; i < sizeof(target) - 1 && text[i] != '\0' && text[i] != ' '; i++)
		target[i] = text[i];
	target[i] = '\0';
	text += i;

	if (target[0] == '\0' || !target_is_us(target))
		return;

	while (*text == ' ')
		text++;

	for (i = 0; i < sizeof(param) - 1 && text[i] != '\0' && text[i] != ' '; i++)
		param[i] = text[i];
	param[i] = '\0';
	text += i;

	while (*text == ' ')
		text++;

	if (!rb_strcasecmp(param, "stats"))
		cmd_stats(source_p, chptr);
	else if (!rb_strcasecmp(param, "check"))
		cmd_check(source_p, chptr, text);
	else if (!rb_strcasecmp(param, "fdstat"))
		cmd_fdstat(source_p, chptr);
	else if (!rb_strcasecmp(param, "help") || param[0] == '\0')
		cmd_help(source_p, chptr);
	else
		report(chptr, "Unknown command %s, try !all help",
			param);
}
