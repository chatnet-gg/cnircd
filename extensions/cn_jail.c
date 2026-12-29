/*
 * cn_jail.c: JAIL and UNJAIL -- put a user in one channel and keep them there, network-wide.
 *
 *   JAIL [%]<nick|user@host|host> [duration] [:reason]      JAIL -<mask> | UNJAIL <mask|nick>      JAIL [LIST]
 *
 * A jailed user is taken out of every other channel and put in general::jail_channel (default #STD). They can talk
 * there and only there: no private messages (not to operators either), no JOIN, PART, NICK or anything else; only
 * PING, PONG, ADMIN and QUIT also work. When the jail ends or is removed they are taken out of the channel and
 * rejoin their channels by hand. Operators, services and kline_exempt clients are never jailed.
 *
 * The list travels as ENCAP * JAIL ADD/DEL, is kept in var/jail.db and is sent to servers that link.
 * Each server enforces it on its own users. SHUN (cn_shun) is a different thing and is not changed by this.
 */

#include "stdinc.h"
#include "modules.h"
#include "hook.h"
#include "channel.h"
#include "ratelimit.h"
#include "newconf.h"
#include "client.h"
#include "ircd.h"
#include "send.h"
#include "msg.h"
#include "parse.h"
#include "hash.h"
#include "match.h"
#include "numeric.h"
#include "s_conf.h"
#include "s_newconf.h"
#include "s_serv.h"
#include "snomask.h"
#include "logger.h"

#define CNS_FILE "jail.db"
#define CNS_CHANNEL "#STD"
#define CNS_DEFAULT_MINUTES (24 * 60)
#define CNS_MAX_MINUTES (365 * 24 * 60)

static const char cn_jail_desc[] = "JAIL/UNJAIL: keep a user in one channel, where they can still talk, network-wide.";

struct jail
{
	rb_dlink_node node;
	char *mask;		/* user@host */
	char *reason;
	char *setter;
	bool soft;		/* only applies to users who are not logged in */
	time_t set;
	time_t expires;		/* 0 = until removed */
};

static rb_dlink_list jails;

/* Removals are remembered until the removed jail would have run out, so a server that missed one (netsplit)
 * cannot bring it back. */
struct gone
{
	rb_dlink_node node;
	char *mask;
	time_t when;		/* removed at: covers every jail on this mask set up to then */
	time_t until;		/* forget the removal after this */
};
static rb_dlink_list gones;

static struct gone *
gone_find(const char *mask)
{
	rb_dlink_node *ptr;

	RB_DLINK_FOREACH(ptr, gones.head)
	{
		struct gone *g = ptr->data;

		if (!irccmp(g->mask, mask))
			return g;
	}
	return NULL;
}

static void
gone_free(struct gone *g)
{
	rb_dlinkDelete(&g->node, &gones);
	rb_free(g->mask);
	rb_free(g);
}

/* true when this is news to us */
static bool
gone_put(const char *mask, time_t when, time_t until)
{
	struct gone *g = gone_find(mask);

	if (until <= rb_current_time() || (g != NULL && when <= g->when))
		return false;
	if (g == NULL)
	{
		g = rb_malloc(sizeof(*g));
		g->mask = rb_strdup(mask);
		rb_dlinkAdd(g, &g->node, &gones);
	}
	g->when = when;
	if (until > g->until)
		g->until = until;
	return true;
}
static struct ev_entry *expire_event;
static struct ev_entry *cell_event;

/* general::jail_channel -- where jailed users are gathered (empty = off) */
static char jail_channel[CHANNELLEN + 1] = CNS_CHANNEL;

/* the users WE put in the channel, so that only those are taken out again */
struct inmate
{
	struct Client *client;
	rb_dlink_node node;
};
static rb_dlink_list inmates;

static int modinit(void);
static void moddeinit(void);
static void mo_jail(struct MsgBuf *, struct Client *, struct Client *, int, const char **);
static void me_jail(struct MsgBuf *, struct Client *, struct Client *, int, const char **);
static void mo_unjail(struct MsgBuf *, struct Client *, struct Client *, int, const char **);
static void jail_conf_reset(void *);
static void jail_ignore(struct MsgBuf *, struct Client *, struct Client *, int, const char **);
static void jail_message_handler(void *);
static void jail_multiline_channel(void *);
static void jail_multiline_user(void *);
static void jail_unknown_command(void *);
static void jail_client_exit(void *);
static void jail_server_introduced(void *);
static void jail_whois(void *);
static void jail_conf_set_channel(void *);
static void cell_sweep(void *);
static void cell_forget(struct Client *);

struct Message jail_msgtab = {
	"JAIL", 0, 0, 0, 0,
	{mg_unreg, mg_not_oper, mg_ignore, mg_ignore, {me_jail, 2}, {mo_jail, 1}}
};

struct Message unjail_msgtab = {
	"UNJAIL", 0, 0, 0, 0,
	{mg_unreg, mg_not_oper, mg_ignore, mg_ignore, mg_ignore, {mo_unjail, 2}}
};

mapi_clist_av1 cn_jail_clist[] = { &jail_msgtab, &unjail_msgtab, NULL };

mapi_hfn_list_av1 cn_jail_hfnlist[] = {
	{ "message_handler", jail_message_handler },
	{ "multiline_message_channel", jail_multiline_channel },
	{ "multiline_message_user", jail_multiline_user },
	{ "unknown_command", jail_unknown_command },
	{ "doing_whois", jail_whois },
	{ "doing_whois_global", jail_whois },
	{ "client_exit", jail_client_exit },
	{ "server_introduced", jail_server_introduced },
	{ "conf_read_start", jail_conf_reset },
	{ NULL, NULL }
};

DECLARE_MODULE_AV2(cn_jail, modinit, moddeinit, cn_jail_clist, NULL, cn_jail_hfnlist, NULL, NULL, cn_jail_desc);

/* ---- the list ---- */

static void
jail_free(struct jail *s)
{
	rb_free(s->mask);
	rb_free(s->reason);
	rb_free(s->setter);
	rb_free(s);
}

static struct jail *
jail_find_mask(const char *mask, bool soft)
{
	rb_dlink_node *ptr;

	RB_DLINK_FOREACH(ptr, jails.head)
	{
		struct jail *s = ptr->data;

		if (s->soft == soft && !irccmp(s->mask, mask))
			return s;
	}
	return NULL;
}

static bool
jail_matches(const struct jail *s, struct Client *c)
{
	char buf[BUFSIZE];
	char *host;

	rb_strlcpy(buf, s->mask, sizeof(buf));
	if ((host = strchr(buf, '@')) == NULL)
		return false;
	*host++ = '\0';

	if (!match(buf, c->username))
		return false;
	return match(host, c->host) || match(host, c->orighost) || match(host, c->sockhost)
		|| match_ips(host, c->sockhost);
}

static bool
jail_exempt(struct Client *c)
{
	return IsOper(c) || IsService(c) || IsExemptKline(c);
}

/* is this client jailed right now? (a user, local or remote) */
static bool
is_jailed(struct Client *c)
{
	rb_dlink_node *ptr;
	time_t now = rb_current_time();

	if (c == NULL || !IsPerson(c) || jail_exempt(c))
		return false;

	RB_DLINK_FOREACH(ptr, jails.head)
	{
		struct jail *s = ptr->data;

		if (s->expires != 0 && s->expires <= now)
			continue;
		if (s->soft && c->user != NULL && !EmptyString(c->user->suser))
			continue;
		if (jail_matches(s, c))
			return true;
	}
	return false;
}

/* ---- the channel where the jailed are gathered ---- */

static struct inmate *
inmate_find(struct Client *c)
{
	rb_dlink_node *ptr;

	RB_DLINK_FOREACH(ptr, inmates.head)
	{
		if (((struct inmate *) ptr->data)->client == c)
			return ptr->data;
	}
	return NULL;
}

static void
jail_conf_set_channel(void *data)
{
	if (!EmptyString((const char *) data))
		rb_strlcpy(jail_channel, data, sizeof(jail_channel));
}

static void
jail_conf_reset(void *unused)
{
	rb_strlcpy(jail_channel, CNS_CHANNEL, sizeof(jail_channel));
}

static void
cell_part(struct Client *c, struct membership *msptr)
{
	struct Channel *chptr = msptr->chptr;

	sendto_server(NULL, chptr, CAP_TS6, NOCAPS, ":%s PART %s", use_id(c), chptr->chname);
	sendto_channel_local(c, ALL_MEMBERS, chptr, ":%s!%s@%s PART %s", c->name, c->username, c->host, chptr->chname);
	remove_user_from_channel(msptr);
}

/* idempotent: whatever happened (new connection, kick, forced join) the user ends up in the jail and nowhere else */
static void
cell_enter(struct Client *c)
{
	struct Channel *chptr;
	struct membership *msptr;
	struct inmate *j;
	rb_dlink_node *ptr, *next;
	bool isnew = false;

	if (c == NULL || !MyClient(c) || !IsPerson(c))
		return;
	if (*jail_channel != '#' || !check_channel_name(jail_channel) || strlen(jail_channel) > CHANNELLEN)
		return;

	if (inmate_find(c) == NULL)
	{
		j = rb_malloc(sizeof(*j));
		j->client = c;
		rb_dlinkAdd(j, &j->node, &inmates);
	}

	RB_DLINK_FOREACH_SAFE(ptr, next, c->user->channel.head)
	{
		msptr = ptr->data;
		if (irccmp(msptr->chptr->chname, jail_channel))
			cell_part(c, msptr);
	}

	if ((chptr = find_channel(jail_channel)) != NULL && find_channel_membership(chptr, c) != NULL)
		return;
	if (chptr == NULL && (chptr = get_or_create_channel(c, jail_channel, &isnew)) == NULL)
		return;

	add_user_to_channel(chptr, c, 0);
	credit_client_join(c);
	send_channel_join(chptr, c);

	if (isnew)
	{
		const char *modes;

		chptr->channelts = rb_current_time();
		chptr->mode.mode |= ConfigChannel.autochanmodes;
		modes = channel_modes(chptr, &me);
		sendto_server(NULL, chptr, CAP_TS6, NOCAPS, ":%s SJOIN %ld %s %s :%s",
			      me.id, (long) chptr->channelts, chptr->chname, modes, c->id);
	}
	else
	{
		sendto_server(NULL, chptr, CAP_TS6, NOCAPS, ":%s JOIN %ld %s +",
			      use_id(c), (long) chptr->channelts, chptr->chname);
	}

	del_invite(chptr, c);
	if (chptr->topic != NULL)
	{
		sendto_one(c, form_str(RPL_TOPIC), me.name, c->name, chptr->chname, chptr->topic);
		sendto_one(c, form_str(RPL_TOPICWHOTIME), me.name, c->name, chptr->chname,
			   chptr->topic_info, (long long) chptr->topic_time);
	}
	if (NotClientCapable(c, CLICAP_NO_IMPLICIT_NAMES))
		channel_member_names(chptr, c, 1);
}

/* the jail is over: take the user out of the channel again (only if we put them there) */
static void
cell_release(struct inmate *j)
{
	struct Client *c = j->client;
	struct Channel *chptr;
	struct membership *msptr;

	rb_dlinkDelete(&j->node, &inmates);
	rb_free(j);

	if ((chptr = find_channel(jail_channel)) == NULL)
		return;
	if ((msptr = find_channel_membership(chptr, c)) == NULL)
		return;

	sendto_server(NULL, chptr, CAP_TS6, NOCAPS, ":%s PART %s", use_id(c), chptr->chname);
	sendto_channel_local(c, ALL_MEMBERS, chptr, ":%s!%s@%s PART %s",
			     c->name, c->username, c->host, chptr->chname);
	remove_user_from_channel(msptr);
}

/* a client that is going away: forget it, without sending anything */
static void
cell_forget(struct Client *c)
{
	struct inmate *j = inmate_find(c);

	if (j == NULL)
		return;
	rb_dlinkDelete(&j->node, &inmates);
	rb_free(j);
}

/* every few seconds: jailed users that are not in the channel yet go in, those whose jail has ended come out.
 * (A user is also put in at their first command, below, so a new connection does not wait for this.) */
static void
cell_sweep(void *unused)
{
	rb_dlink_node *ptr, *next;

	RB_DLINK_FOREACH_SAFE(ptr, next, inmates.head)
	{
		struct inmate *j = ptr->data;

		if (!is_jailed(j->client))
			cell_release(j);
	}

	RB_DLINK_FOREACH_SAFE(ptr, next, lclient_list.head)
	{
		struct Client *c = ptr->data;

		if (IsPerson(c) && is_jailed(c))
			cell_enter(c);
	}
}

/* ---- the file ---- */

/* The list is state, so it lives with ban.db in var/. */
static void
jail_path(char *path, size_t len)
{
	const char *db = ircd_paths[IRCD_PATH_BANDB];
	const char *slash = strrchr(db, '/');

	if (getenv("CN_JAIL_FILE") != NULL)	/* test labs: one list per server sharing one install */
		rb_strlcpy(path, getenv("CN_JAIL_FILE"), len);
	else if (slash == NULL)
		rb_strlcpy(path, CNS_FILE, len);
	else
		snprintf(path, len, "%.*s/%s", (int)(slash - db), db, CNS_FILE);
}

/* Where the list was kept before var/, next to ircd.conf. Only read, when var/ has none yet. */
static void
jail_old_path(char *path, size_t len)
{
	const char *cf = ConfigFileEntry.configfile;
	const char *slash = cf != NULL ? strrchr(cf, '/') : NULL;

	if (slash == NULL)
		snprintf(path, len, "%s/%s", ircd_paths[IRCD_PATH_ETC], CNS_FILE);
	else
		snprintf(path, len, "%.*s/%s", (int)(slash - cf), cf, CNS_FILE);
}

static void
jail_save(void)
{
	char path[PATH_MAX], tmp[PATH_MAX];
	rb_dlink_node *ptr;
	FILE *f;

	jail_path(path, sizeof(path));
	snprintf(tmp, sizeof(tmp), "%s.new", path);
	if ((f = fopen(tmp, "w")) == NULL)
	{
		ilog(L_MAIN, "cn_jail: cannot write %s", tmp);
		return;
	}
	RB_DLINK_FOREACH(ptr, jails.head)
	{
		struct jail *s = ptr->data;

		fprintf(f, "%d\t%ld\t%ld\t%s\t%s\t%s\n", s->soft ? 1 : 0, (long) s->expires, (long) s->set,
			s->setter, s->mask, s->reason);
	}
	RB_DLINK_FOREACH(ptr, gones.head)
	{
		struct gone *g = ptr->data;

		fprintf(f, "-\t%ld\t%ld\t%s\n", (long) g->when, (long) g->until, g->mask);
	}
	if (fclose(f) != 0 || rename(tmp, path) != 0)
		ilog(L_MAIN, "cn_jail: cannot replace %s", path);
}

static void jail_expire(void *);
static void jail_put(const char *mask, bool soft, time_t expires, time_t set, const char *setter, const char *reason);

static void
jail_load(void)
{
	char path[PATH_MAX], line[BUFSIZE * 2];
	bool moved = false;
	FILE *f;

	jail_path(path, sizeof(path));
	if ((f = fopen(path, "r")) == NULL)
	{
		if (errno != ENOENT || getenv("CN_JAIL_FILE") != NULL)
			return;
		jail_old_path(path, sizeof(path));
		if ((f = fopen(path, "r")) == NULL)
			return;
		moved = true;
	}
	while (fgets(line, sizeof(line), f) != NULL)
	{
		char *fld[6], *p = line;
		int n;

		line[strcspn(line, "\r\n")] = '\0';
		if (!strncmp(line, "-\t", 2))
		{
			char *when = line + 2, *until, *mask;

			if ((until = strchr(when, '\t')) != NULL && (mask = strchr(until + 1, '\t')) != NULL)
				(void) gone_put(mask + 1, (time_t) atol(when), (time_t) atol(until + 1));
			continue;
		}
		for (n = 0; n < 5; n++)
		{
			fld[n] = p;
			if ((p = strchr(p, '\t')) == NULL)
				break;
			*p++ = '\0';
		}
		if (n < 5)
			continue;
		fld[5] = p;
		jail_put(fld[4], atoi(fld[0]) != 0, (time_t) atol(fld[1]), (time_t) atol(fld[2]), fld[3], fld[5]);
	}
	fclose(f);
	if (moved)
	{
		ilog(L_MAIN, "cn_jail: jails read from %s, now kept in var/; the old file can be removed", path);
		jail_save();
	}
}

/* ---- adding and removing ---- */

static void
clean_text(char *s)
{
	for (; *s != '\0'; s++)
		if (*s == '\t' || *s == '\n' || *s == '\r')
			*s = ' ';
}

/* Add or replace. Returns true when the list changed (a newer copy replaces an older one, an equal or older
 * copy of what we already have is ignored, so a burst never undoes a fresh change). */
static bool
jail_add(const char *mask, bool soft, time_t expires, time_t set, const char *setter, const char *reason)
{
	struct jail *s = jail_find_mask(mask, soft);
	struct gone *g = gone_find(mask);

	if (g != NULL)
	{
		if (set <= g->when)
			return false;	/* removed after this copy was made */
		gone_free(g);
	}
	if (s != NULL)
	{
		if (set <= s->set)
			return false;
		rb_dlinkDelete(&s->node, &jails);
		jail_free(s);
	}
	s = rb_malloc(sizeof(*s));
	s->mask = rb_strdup(mask);
	s->soft = soft;
	s->expires = expires;
	s->set = set;
	s->setter = rb_strdup(setter);
	s->reason = rb_strdup(reason);
	clean_text(s->reason);
	rb_dlinkAdd(s, &s->node, &jails);
	return true;
}

static void
jail_put(const char *mask, bool soft, time_t expires, time_t set, const char *setter, const char *reason)
{
	if (expires != 0 && expires <= rb_current_time())
		return;
	(void) jail_add(mask, soft, expires, set, setter, reason);
}

/* Remove the jails on mask and remember it. A live removal (all) takes whatever is there; one replayed at link time
 * only takes what was set before it, and keeps the sender's end date. Returns true when something changed. */
static bool
jail_remove(const char *mask, time_t when, time_t until, bool all)
{
	bool found = false;
	int soft;

	for (soft = 0; soft < 2; soft++)
	{
		struct jail *s = jail_find_mask(mask, soft != 0);
		time_t end;

		if (s == NULL || (!all && s->set > when))
			continue;
		if (s->set > when)
			when = s->set;
		end = s->expires != 0 ? s->expires : when + CNS_MAX_MINUTES * 60;
		if (end > until)
			until = end;
		rb_dlinkDelete(&s->node, &jails);
		jail_free(s);
		found = true;
	}
	if (until == 0)
		until = when + CNS_MAX_MINUTES * 60;
	/* run out but not swept yet: remember it all the same, the caller reads the record */
	if (until <= rb_current_time())
		until = rb_current_time() + 60;
	return gone_put(mask, when, until) || found;
}

static void
jail_expire(void *unused)
{
	rb_dlink_node *ptr, *next;
	bool changed = false;
	time_t now = rb_current_time();

	RB_DLINK_FOREACH_SAFE(ptr, next, jails.head)
	{
		struct jail *s = ptr->data;

		if (s->expires == 0 || s->expires > now)
			continue;
		sendto_realops_snomask(SNO_GENERAL, L_ALL, "Jail on %s%s expired", s->soft ? "%" : "", s->mask);
		rb_dlinkDelete(&s->node, &jails);
		jail_free(s);
		changed = true;
	}
	RB_DLINK_FOREACH_SAFE(ptr, next, gones.head)
	{
		if (((struct gone *) ptr->data)->until > now)
			continue;
		gone_free(ptr->data);
		changed = true;
	}
	if (changed)
		jail_save();
}

/* ---- parsing ---- */

/* minutes, or -1 when this does not look like a duration */
static long
parse_duration(const char *str)
{
	char *end;
	long n;

	if (EmptyString(str) || !isdigit((unsigned char) *str))
		return -1;
	n = strtol(str, &end, 10);
	switch (*end)
	{
	case '\0': case 'm': case 'M': break;
	case 's': case 'S': n = (n + 59) / 60; break;
	case 'h': case 'H': n *= 60; break;
	case 'd': case 'D': n *= 24 * 60; break;
	case 'w': case 'W': n *= 7 * 24 * 60; break;
	default: return -1;
	}
	if (end[0] != '\0' && end[1] != '\0')
		return -1;
	return n > CNS_MAX_MINUTES ? CNS_MAX_MINUTES : n;
}

static bool
mask_too_broad(const char *mask)
{
	const char *at = strchr(mask, '@');
	const char *p;

	/* the host part has to hold something real, so *@* or *@*.* cannot jail the whole network */
	for (p = at != NULL ? at + 1 : mask; *p != '\0'; p++)
		if (*p != '*' && *p != '?' && *p != '.')
			return false;
	return true;
}

static void
format_left(time_t when, char *buf, size_t len)
{
	long left;

	if (when == 0)
	{
		rb_strlcpy(buf, "until removed", len);
		return;
	}
	left = (long) (when - rb_current_time());
	if (left < 0)
		left = 0;
	if (left >= 86400)
		snprintf(buf, len, "%ldd %ldh", left / 86400, (left % 86400) / 3600);
	else if (left >= 3600)
		snprintf(buf, len, "%ldh %ldm", left / 3600, (left % 3600) / 60);
	else
		snprintf(buf, len, "%ldm", (left + 59) / 60);
}

static void
jail_list(struct Client *source_p)
{
	rb_dlink_node *ptr;
	int n = 0;

	jail_expire(NULL);
	RB_DLINK_FOREACH(ptr, jails.head)
	{
		struct jail *s = ptr->data;
		char left[64];

		format_left(s->expires, left, sizeof(left));
		sendto_one_notice(source_p, ":JAIL: %s%s (%s, by %s) [%s]", s->soft ? "%" : "", s->mask, left, s->setter, s->reason);
		n++;
	}
	sendto_one_notice(source_p, ":JAIL: %d jail%s", n, n == 1 ? "" : "s");
}

/* ---- the commands ---- */

static void
mo_jail(struct MsgBuf *msgbuf_p, struct Client *client_p, struct Client *source_p, int parc, const char *parv[])
{
	const char *tgt, *reason = "No reason";
	char mask[BUFSIZE], setter[NICKLEN + 1], tmp[BUFSIZE], reason_buf[BUFSIZE];
	bool soft = false, remove = false;
	long minutes = CNS_DEFAULT_MINUTES;
	struct Client *target_p;
	time_t now = rb_current_time(), expires;

	if (!HasPrivilege(source_p, "oper:kline"))
	{
		sendto_one(source_p, form_str(ERR_NOPRIVS), me.name, source_p->name, "kline");
		return;
	}
	if (parc < 2 || !irccmp(parv[1], "LIST"))
	{
		jail_list(source_p);
		return;
	}

	tgt = parv[1];
	if (*tgt == '+' || *tgt == '-')
		remove = *tgt++ == '-';
	if (*tgt == '%')
	{
		soft = true;
		tgt++;
	}
	if (EmptyString(tgt))
	{
		sendto_one_notice(source_p, ":JAIL: usage: JAIL [+][%%]<nick|user@host|host> [duration] [:reason]  |  JAIL -<user@host|host>");
		return;
	}

	if (strchr(tgt, '@') != NULL)
		rb_strlcpy(mask, tgt, sizeof(mask));
	else if (!remove && (target_p = find_named_person(tgt)) != NULL)
	{
		if (IsOper(target_p) || IsService(target_p))
		{
			sendto_one_notice(source_p, ":JAIL: %s is an oper or a service", target_p->name);
			return;
		}
		snprintf(mask, sizeof(mask), "*@%s", target_p->sockhost);
	}
	else if (strpbrk(tgt, ".:*?") != NULL)
		snprintf(mask, sizeof(mask), "*@%s", tgt);
	else
	{
		sendto_one_numeric(source_p, ERR_NOSUCHNICK, form_str(ERR_NOSUCHNICK), tgt);
		return;
	}
	if (strlen(mask) > 100)
	{
		sendto_one_notice(source_p, ":JAIL: mask too long");
		return;
	}

	snprintf(setter, sizeof(setter), "%s", source_p->name);

	if (remove)
	{
		if (jail_find_mask(mask, false) == NULL && jail_find_mask(mask, true) == NULL)
		{
			sendto_one_notice(source_p, ":JAIL: no jail on %s", mask);
			return;
		}
		(void) jail_remove(mask, now, 0, true);
		jail_save();
		sendto_match_servs(source_p, "*", CAP_ENCAP, NOCAPS, "ENCAP * JAIL DEL %s %ld", mask,
				   (long) gone_find(mask)->when);
		sendto_realops_snomask(SNO_GENERAL, L_ALL | L_NETWIDE, "%s removed the jail on %s", get_oper_name(source_p), mask);
		ilog(L_MAIN, "JAIL removed %s by %s", mask, get_oper_name(source_p));
		return;
	}

	if (mask_too_broad(mask))
	{
		sendto_one_notice(source_p, ":JAIL: %s is too broad", mask);
		return;
	}

	/* [duration] [:reason]: a second parameter that is not a duration starts the reason; the words of a reason
	 * typed without the colon are joined */
	if (parc >= 3)
	{
		long m = parse_duration(parv[2]);
		int first = 2, i;

		if (m >= 0)
		{
			minutes = m;
			first = 3;
		}
		reason_buf[0] = '\0';
		for (i = first; i < parc && parv[i] != NULL; i++)
		{
			if (reason_buf[0] != '\0')
				rb_strlcat(reason_buf, " ", sizeof(reason_buf));
			rb_strlcat(reason_buf, parv[i], sizeof(reason_buf));
		}
		if (reason_buf[0] != '\0')
			reason = reason_buf;
	}
	expires = minutes == 0 ? 0 : now + minutes * 60;
	/* set again right after a removal: must count as newer than it */
	if (gone_find(mask) != NULL && gone_find(mask)->when >= now)
		now = gone_find(mask)->when + 1;
	rb_strlcpy(tmp, reason, sizeof(tmp));
	clean_text(tmp);

	if (!jail_add(mask, soft, expires, now, setter, tmp))
	{
		sendto_one_notice(source_p, ":JAIL: %s is already jailed", mask);
		return;
	}
	jail_save();
	sendto_match_servs(source_p, "*", CAP_ENCAP, NOCAPS, "ENCAP * JAIL ADD %s%s %ld %ld %s :%s", soft ? "%" : "", mask,
			   (long) expires, (long) now, setter, tmp);
	{
		char left[64];

		format_left(expires, left, sizeof(left));
		sendto_realops_snomask(SNO_GENERAL, L_ALL | L_NETWIDE, "%s jailed %s%s (%s) [%s]", get_oper_name(source_p),
				       soft ? "%" : "", mask, left, tmp);
	}
	ilog(L_MAIN, "JAIL added %s by %s [%s]", mask, get_oper_name(source_p), tmp);
}

static void
mo_unjail(struct MsgBuf *msgbuf_p, struct Client *client_p, struct Client *source_p, int parc, const char *parv[])
{
	char tgt[BUFSIZE];
	const char *av[3] = { "JAIL", tgt, NULL };
	struct Client *target_p;

	/* a nick stands for the same mask JAIL made out of it */
	if (strchr(parv[1], '@') == NULL && strpbrk(parv[1], ".:*?") == NULL && (target_p = find_named_person(parv[1])) != NULL)
		snprintf(tgt, sizeof(tgt), "-*@%s", target_p->sockhost);
	else
		snprintf(tgt, sizeof(tgt), "-%s", parv[1]);
	mo_jail(msgbuf_p, client_p, source_p, 2, av);
}

/* ENCAP * JAIL ADD <[%]mask> <expires> <set> <setter> :reason   |   ENCAP * JAIL DEL <mask> */
static void
me_jail(struct MsgBuf *msgbuf_p, struct Client *client_p, struct Client *source_p, int parc, const char *parv[])
{
	if (!IsServer(source_p) && !(IsPerson(source_p) && (IsOper(source_p) || IsService(source_p))))
		return;

	if (!irccmp(parv[1], "ADD") && parc >= 7)
	{
		const char *mask = parv[2];
		bool soft = false;

		if (*mask == '%')
		{
			soft = true;
			mask++;
		}
		if (strchr(mask, '@') == NULL || strlen(mask) > 100 || mask_too_broad(mask))
			return;
		if (jail_add(mask, soft, (time_t) atol(parv[3]), (time_t) atol(parv[4]), parv[5], parv[6]))
		{
			jail_save();
			/* news that reached us from a server (a link just made): pass it on to the rest of our side */
			if (IsServer(source_p))
				sendto_server(client_p, NULL, CAP_TS6 | CAP_ENCAP, NOCAPS, ":%s ENCAP * JAIL ADD %s %s %s %s :%s",
					      use_id(source_p), parv[2], parv[3], parv[4], parv[5], parv[6]);
		}
	}
	else if (!irccmp(parv[1], "DEL") && parc >= 3)
	{
		time_t when = parc > 3 ? (time_t) atol(parv[3]) : rb_current_time();

		if (jail_remove(parv[2], when, 0, true))
			jail_save();
	}
	/* GONE <mask> <when> <until>: a removal replayed to a server that links (older versions ignore it) */
	else if (!irccmp(parv[1], "GONE") && parc >= 5)
	{
		if (strchr(parv[2], '@') == NULL || strlen(parv[2]) > 100)
			return;
		if (jail_remove(parv[2], (time_t) atol(parv[3]), (time_t) atol(parv[4]), false))
		{
			jail_save();
			sendto_server(client_p, NULL, CAP_TS6 | CAP_ENCAP, NOCAPS, ":%s ENCAP * JAIL GONE %s %s %s",
				      use_id(source_p), parv[2], parv[3], parv[4]);
		}
	}
}

/* ---- the effect ---- */

static void
jail_ignore(struct MsgBuf *msgbuf_p, struct Client *client_p, struct Client *source_p, int parc, const char *parv[])
{
	/* nothing, and nothing is sent back: a jailed client learns nothing from what it types */
}

static void
jail_message_handler(void *data_)
{
	hook_data *data = data_;
	struct Client *c = data->client;
	struct MsgBuf *msgbuf_p = data->arg1;
	struct MessageEntry *entry = data->arg2;
	const char *cmd = msgbuf_p->cmd;

	if (c == NULL || !MyClient(c) || !IsPerson(c) || EmptyString(cmd))
		return;
	if (!irccmp(cmd, "QUIT"))
		return;
	if (!is_jailed(c))
		return;
	cell_enter(c);
	if (!irccmp(cmd, "PING") || !irccmp(cmd, "PONG") || !irccmp(cmd, "ADMIN"))
		return;
	/* talking is allowed to the jail channel only, as the single target */
	if ((!irccmp(cmd, "PRIVMSG") || !irccmp(cmd, "NOTICE") || !irccmp(cmd, "TAGMSG")) &&
			msgbuf_p->n_para > 1 && !irccmp(msgbuf_p->para[1], jail_channel))
		return;
	/* a multiline message to the jail channel; where a batch ends up is checked again when it is sent */
	if (!irccmp(cmd, "BATCH") && msgbuf_p->n_para > 1 && (*msgbuf_p->para[1] == '-' ||
			(msgbuf_p->n_para > 3 && !irccmp(msgbuf_p->para[3], jail_channel))))
		return;

	entry->handler = jail_ignore;
	entry->min_para = 0;
}

/* a batch opened before the jail must not reach anywhere else */
static void
jail_multiline_channel(void *data_)
{
	hook_data_privmsg_channel *data = data_;

	if (MyClient(data->source_p) && is_jailed(data->source_p) && irccmp(data->chptr->chname, jail_channel))
		data->approved = 1;
}

static void
jail_multiline_user(void *data_)
{
	hook_data_privmsg_user *data = data_;

	if (MyClient(data->source_p) && is_jailed(data->source_p))
		data->approved = 1;
}

/* an unknown command from a jailed client gets no "Unknown command" back either */
static void
jail_unknown_command(void *data_)
{
	hook_data *data = data_;

	if (data->client != NULL && MyClient(data->client) && is_jailed(data->client))
		*(int *) data->arg2 = 1;
}

/* opers see "is jailed" in WHOIS */
static void
jail_whois(void *data_)
{
	hook_data_client *data = data_;

	if (data->client != NULL && IsOper(data->client) && is_jailed(data->target))
		sendto_one_numeric(data->client, RPL_WHOISSPECIAL, form_str(RPL_WHOISSPECIAL), data->target->name,
				   "is jailed");
}

static void
jail_client_exit(void *data_)
{
	hook_data_client_exit *data = data_;

	if (data->target != NULL && MyClient(data->target))
	{
		cell_forget(data->target);
	}
}

/* a server that links gets the list from us */
static void
jail_server_introduced(void *data_)
{
	hook_data_client *data = data_;
	struct Client *target_p = data->target;
	rb_dlink_node *ptr;
	time_t now = rb_current_time();

	if (data->client != &me || target_p == NULL || !IsServer(target_p))
		return;

	RB_DLINK_FOREACH(ptr, gones.head)
	{
		struct gone *g = ptr->data;

		if (g->until > now)
			sendto_one(target_p, ":%s ENCAP %s JAIL GONE %s %ld %ld", me.id, target_p->name, g->mask,
				   (long) g->when, (long) g->until);
	}

	RB_DLINK_FOREACH(ptr, jails.head)
	{
		struct jail *s = ptr->data;

		if (s->expires != 0 && s->expires <= now)
			continue;
		sendto_one(target_p, ":%s ENCAP %s JAIL ADD %s%s %ld %ld %s :%s", me.id, target_p->name, s->soft ? "%" : "",
			   s->mask, (long) s->expires, (long) s->set, s->setter, s->reason);
	}
}

static int
modinit(void)
{
	jail_load();
	expire_event = rb_event_add("cn_jail_expire", jail_expire, NULL, 60);
	cell_event = rb_event_add("cn_jail_cell", cell_sweep, NULL, 5);
	add_conf_item("general", "jail_channel", CF_QSTRING, jail_conf_set_channel);
	return 0;
}

static void
moddeinit(void)
{
	rb_dlink_node *ptr, *next;

	rb_event_delete(expire_event);
	rb_event_delete(cell_event);
	remove_conf_item("general", "jail_channel");
	RB_DLINK_FOREACH_SAFE(ptr, next, inmates.head)
		cell_release(ptr->data);
	RB_DLINK_FOREACH_SAFE(ptr, next, gones.head)
		gone_free(ptr->data);
	RB_DLINK_FOREACH_SAFE(ptr, next, jails.head)
	{
		rb_dlinkDelete(ptr, &jails);
		jail_free(ptr->data);
	}
}
