/*
 * cn_shun.c: SHUN, TEMPSHUN -- silence a user without disconnecting them (the UnrealIRCd behaviour, our way)
 *
 *   SHUN [+][%]<nick|user@host|host> [duration] [:reason]    add (a nick becomes *@its-real-ip)
 *   SHUN -<user@host|host>                                  remove
 *   SHUN [LIST]                                             list
 *   TEMPSHUN [+|-]<nick> [:reason]                          shun this connection only, gone when it disconnects
 *
 * A shunned user stays connected and can read the channels but every command they send is silently ignored,
 * with no reply at all (UnrealIRCd does the same, to save traffic). Only PING, PONG, ADMIN and QUIT still work;
 * UnrealIRCd lets QUIT through no more than we have to, but a polite goodbye costs nothing. The match uses the
 * real host and the real IP as well as the shown host, and an IP can be a CIDR range (2001:db8:1:2::/64).
 *
 * A "%" in front of the mask makes it a soft shun: it only applies to users who are not logged in to services
 * (UnrealIRCd's %-prefix). Opers and clients in an auth{} block with kline_exempt are never shunned, which is
 * our "except ban { type shun }".
 *
 * Duration: 30m, 12h, 7d, 2w, or a plain number of minutes; 0 = until removed; the default is 1 day, the maximum
 * one year. The list is network-wide: it travels as ENCAP * SHUN ADD/DEL, every server keeps it in var/shun.db
 * to the running ircd.conf, and a server that links gets the list from its peer. Services can use the same
 * ENCAP commands, so a services command can sit on top of this.
 *
 * Opers see "is shunned" in the WHOIS of a shunned user.
 *
 * general { shun_channel = "#STD"; };  (empty or unset = off) puts every shunned user of this server in that channel,
 * silently: no notice, no word about who or why. Inside it they can do nothing (every command is ignored, PART
 * included), the only way out is to disconnect. The channel is just the place where the shunned are gathered, so
 * staff can see them all in one NAMES list. When the shun ends, expires or is removed, the user is taken out of the
 * channel again; a user who was in that channel on their own before is left alone.
 *
 * Nothing is flagged on the client: the shun is checked against the list at every command, so removing a
 * shun frees the user at once, and a user who is under another shun stays shunned, with no extra bookkeeping.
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

#define CNS_FILE "shun.db"
#define CNS_DEFAULT_MINUTES (24 * 60)
#define CNS_MAX_MINUTES (365 * 24 * 60)

static const char cn_shun_desc[] = "SHUN/TEMPSHUN: silence a user (all commands ignored) by mask, network-wide.";

struct shun
{
	rb_dlink_node node;
	char *mask;		/* user@host */
	char *reason;
	char *setter;
	bool soft;		/* only applies to users who are not logged in */
	time_t set;
	time_t expires;		/* 0 = until removed */
};

struct tempshun
{
	rb_dlink_node node;
	struct Client *client;
};

static rb_dlink_list shuns;

/* Removals are remembered until the removed shun would have run out, so a server that missed one (netsplit)
 * cannot bring it back. */
struct gone
{
	rb_dlink_node node;
	char *mask;
	time_t when;		/* removed at: covers every shun on this mask set up to then */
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
static rb_dlink_list tempshuns;
static struct ev_entry *expire_event;
static struct ev_entry *jail_event;

/* general::shun_channel -- where shunned users are gathered (empty = off) */
static char *shun_channel = NULL;

/* the users WE put in the channel, so that only those are taken out again */
struct jailed
{
	struct Client *client;
	rb_dlink_node node;
	char chname[CHANNELLEN + 1];	/* where we put them: the setting may change or go away meanwhile */
};
static rb_dlink_list jailed;

static int modinit(void);
static void moddeinit(void);
static void mo_shun(struct MsgBuf *, struct Client *, struct Client *, int, const char **);
static void me_shun(struct MsgBuf *, struct Client *, struct Client *, int, const char **);
static void mo_tempshun(struct MsgBuf *, struct Client *, struct Client *, int, const char **);
static void me_tempshun(struct MsgBuf *, struct Client *, struct Client *, int, const char **);
static void shun_ignore(struct MsgBuf *, struct Client *, struct Client *, int, const char **);
static void shun_message_handler(void *);
static void shun_unknown_command(void *);
static void shun_client_exit(void *);
static void shun_server_introduced(void *);
static void shun_whois(void *);
static void shun_conf_set_channel(void *);
static void shun_conf_reset(void *);
static void jail_sweep(void *);
static void jail_forget(struct Client *);

struct Message shun_msgtab = {
	"SHUN", 0, 0, 0, 0,
	{mg_unreg, mg_not_oper, mg_ignore, mg_ignore, {me_shun, 2}, {mo_shun, 1}}
};

struct Message tempshun_msgtab = {
	"TEMPSHUN", 0, 0, 0, 0,
	{mg_unreg, mg_not_oper, mg_ignore, mg_ignore, {me_tempshun, 2}, {mo_tempshun, 2}}
};

mapi_clist_av1 cn_shun_clist[] = { &shun_msgtab, &tempshun_msgtab, NULL };

mapi_hfn_list_av1 cn_shun_hfnlist[] = {
	{ "message_handler", shun_message_handler },
	{ "unknown_command", shun_unknown_command },
	{ "doing_whois", shun_whois },
	{ "doing_whois_global", shun_whois },
	{ "client_exit", shun_client_exit },
	{ "server_introduced", shun_server_introduced },
	{ "conf_read_start", shun_conf_reset },
	{ NULL, NULL }
};

DECLARE_MODULE_AV2(cn_shun, modinit, moddeinit, cn_shun_clist, NULL, cn_shun_hfnlist, NULL, NULL, cn_shun_desc);

/* ---- the list ---- */

static void
shun_free(struct shun *s)
{
	rb_free(s->mask);
	rb_free(s->reason);
	rb_free(s->setter);
	rb_free(s);
}

static struct shun *
shun_find_mask(const char *mask, bool soft)
{
	rb_dlink_node *ptr;

	RB_DLINK_FOREACH(ptr, shuns.head)
	{
		struct shun *s = ptr->data;

		if (s->soft == soft && !irccmp(s->mask, mask))
			return s;
	}
	return NULL;
}

static bool
shun_matches(const struct shun *s, struct Client *c)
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
shun_exempt(struct Client *c)
{
	return IsOper(c) || IsService(c) || IsExemptKline(c);
}

/* is this client shunned right now? (a user, local or remote) */
static bool
is_shunned(struct Client *c)
{
	rb_dlink_node *ptr;
	time_t now = rb_current_time();

	if (c == NULL || !IsPerson(c) || shun_exempt(c))
		return false;

	if (MyClient(c))
	{
		RB_DLINK_FOREACH(ptr, tempshuns.head)
		{
			if (((struct tempshun *) ptr->data)->client == c)
				return true;
		}
	}

	RB_DLINK_FOREACH(ptr, shuns.head)
	{
		struct shun *s = ptr->data;

		if (s->expires != 0 && s->expires <= now)
			continue;
		if (s->soft && c->user != NULL && !EmptyString(c->user->suser))
			continue;
		if (shun_matches(s, c))
			return true;
	}
	return false;
}

/* ---- the channel where the shunned are gathered ---- */

static struct jailed *
jailed_find(struct Client *c)
{
	rb_dlink_node *ptr;

	RB_DLINK_FOREACH(ptr, jailed.head)
	{
		if (((struct jailed *) ptr->data)->client == c)
			return ptr->data;
	}
	return NULL;
}

static void
shun_conf_set_channel(void *data)
{
	rb_free(shun_channel);
	shun_channel = EmptyString((const char *) data) ? NULL : rb_strdup(data);
}

/* a rehash without the line switches it off */
static void
shun_conf_reset(void *unused)
{
	rb_free(shun_channel);
	shun_channel = NULL;
}

/* put a shunned local user in the channel: no notice, no snomask, no chanop, and the usual checks (ban, +i, +k,
 * +l) do not apply, the same way SVSJOIN skips them */
static void
jail_join(struct Client *c)
{
	struct Channel *chptr;
	struct jailed *j;
	bool isnew = false;

	if (shun_channel == NULL || c == NULL || !MyClient(c) || !IsPerson(c) || jailed_find(c) != NULL)
		return;
	if (*shun_channel != '#' || !check_channel_name(shun_channel) || strlen(shun_channel) > CHANNELLEN)
		return;

	if ((chptr = find_channel(shun_channel)) != NULL && find_channel_membership(chptr, c) != NULL)
		return;	/* already in it on their own: not ours to take out later */

	if (chptr == NULL)
	{
		if ((chptr = get_or_create_channel(c, shun_channel, &isnew)) == NULL)
			return;
	}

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

	j = rb_malloc(sizeof(*j));
	j->client = c;
	rb_strlcpy(j->chname, chptr->chname, sizeof(j->chname));
	rb_dlinkAdd(j, &j->node, &jailed);
}

/* the shun is over: take the user out of the channel again (only if we put them there) */
static void
jail_release(struct jailed *j)
{
	struct Client *c = j->client;
	struct Channel *chptr;
	struct membership *msptr;

	chptr = find_channel(j->chname);
	rb_dlinkDelete(&j->node, &jailed);
	rb_free(j);

	if (chptr == NULL)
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
jail_forget(struct Client *c)
{
	struct jailed *j = jailed_find(c);

	if (j == NULL)
		return;
	rb_dlinkDelete(&j->node, &jailed);
	rb_free(j);
}

/* every few seconds: shunned users that are not in the channel yet go in, those whose shun has ended come out.
 * (A user is also put in at their first command, below, so a new connection does not wait for this.) */
static void
jail_sweep(void *unused)
{
	rb_dlink_node *ptr, *next;

	if (shun_channel == NULL)
	{
		/* switched off with users still in: let them go */
		RB_DLINK_FOREACH_SAFE(ptr, next, jailed.head)
			jail_release(ptr->data);
		return;
	}

	RB_DLINK_FOREACH_SAFE(ptr, next, jailed.head)
	{
		struct jailed *j = ptr->data;

		if (!is_shunned(j->client) || irccmp(j->chname, shun_channel))
			jail_release(j);
	}

	RB_DLINK_FOREACH_SAFE(ptr, next, lclient_list.head)
	{
		struct Client *c = ptr->data;

		if (IsPerson(c) && is_shunned(c))
			jail_join(c);
	}
}

/* ---- the file ---- */

/* The list is state, so it lives with ban.db in var/. */
static void
shun_path(char *path, size_t len)
{
	const char *db = ircd_paths[IRCD_PATH_BANDB];
	const char *slash = strrchr(db, '/');

	if (getenv("CN_SHUN_FILE") != NULL)	/* test labs: one list per server sharing one install */
		rb_strlcpy(path, getenv("CN_SHUN_FILE"), len);
	else if (slash == NULL)
		rb_strlcpy(path, CNS_FILE, len);
	else
		snprintf(path, len, "%.*s/%s", (int)(slash - db), db, CNS_FILE);
}

/* Where the list was kept before var/, next to ircd.conf. Only read, when var/ has none yet. */
static void
shun_old_path(char *path, size_t len)
{
	const char *cf = ConfigFileEntry.configfile;
	const char *slash = cf != NULL ? strrchr(cf, '/') : NULL;

	if (slash == NULL)
		snprintf(path, len, "%s/%s", ircd_paths[IRCD_PATH_ETC], CNS_FILE);
	else
		snprintf(path, len, "%.*s/%s", (int)(slash - cf), cf, CNS_FILE);
}

static void
shun_save(void)
{
	char path[PATH_MAX], tmp[PATH_MAX];
	rb_dlink_node *ptr;
	FILE *f;

	shun_path(path, sizeof(path));
	snprintf(tmp, sizeof(tmp), "%s.new", path);
	if ((f = fopen(tmp, "w")) == NULL)
	{
		ilog(L_MAIN, "cn_shun: cannot write %s", tmp);
		return;
	}
	RB_DLINK_FOREACH(ptr, shuns.head)
	{
		struct shun *s = ptr->data;

		fprintf(f, "%d\t%ld\t%ld\t%s\t%s\t%s\n", s->soft ? 1 : 0, (long) s->expires, (long) s->set,
			s->setter, s->mask, s->reason);
	}
	RB_DLINK_FOREACH(ptr, gones.head)
	{
		struct gone *g = ptr->data;

		fprintf(f, "-\t%ld\t%ld\t%s\n", (long) g->when, (long) g->until, g->mask);
	}
	if (fclose(f) != 0 || rename(tmp, path) != 0)
		ilog(L_MAIN, "cn_shun: cannot replace %s", path);
}

static void shun_expire(void *);
static void shun_put(const char *mask, bool soft, time_t expires, time_t set, const char *setter, const char *reason);

static void
shun_load(void)
{
	char path[PATH_MAX], line[BUFSIZE * 2];
	bool moved = false;
	FILE *f;

	shun_path(path, sizeof(path));
	if ((f = fopen(path, "r")) == NULL)
	{
		if (errno != ENOENT || getenv("CN_SHUN_FILE") != NULL)
			return;
		shun_old_path(path, sizeof(path));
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
		shun_put(fld[4], atoi(fld[0]) != 0, (time_t) atol(fld[1]), (time_t) atol(fld[2]), fld[3], fld[5]);
	}
	fclose(f);
	if (moved)
	{
		ilog(L_MAIN, "cn_shun: shuns read from %s, now kept in var/; the old file can be removed", path);
		shun_save();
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
shun_add(const char *mask, bool soft, time_t expires, time_t set, const char *setter, const char *reason)
{
	struct shun *s = shun_find_mask(mask, soft);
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
		rb_dlinkDelete(&s->node, &shuns);
		shun_free(s);
	}
	s = rb_malloc(sizeof(*s));
	s->mask = rb_strdup(mask);
	s->soft = soft;
	s->expires = expires;
	s->set = set;
	s->setter = rb_strdup(setter);
	s->reason = rb_strdup(reason);
	clean_text(s->reason);
	rb_dlinkAdd(s, &s->node, &shuns);
	return true;
}

static void
shun_put(const char *mask, bool soft, time_t expires, time_t set, const char *setter, const char *reason)
{
	if (expires != 0 && expires <= rb_current_time())
		return;
	(void) shun_add(mask, soft, expires, set, setter, reason);
}

/* Remove the shuns on mask and remember it. A live removal (all) takes whatever is there; one replayed at link time
 * only takes what was set before it, and keeps the sender's end date. Returns true when something changed. */
static bool
shun_remove(const char *mask, time_t when, time_t until, bool all)
{
	bool found = false;
	int soft;

	for (soft = 0; soft < 2; soft++)
	{
		struct shun *s = shun_find_mask(mask, soft != 0);
		time_t end;

		if (s == NULL || (!all && s->set > when))
			continue;
		if (s->set > when)
			when = s->set;
		end = s->expires != 0 ? s->expires : when + CNS_MAX_MINUTES * 60;
		if (end > until)
			until = end;
		rb_dlinkDelete(&s->node, &shuns);
		shun_free(s);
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
shun_expire(void *unused)
{
	rb_dlink_node *ptr, *next;
	bool changed = false;
	time_t now = rb_current_time();

	RB_DLINK_FOREACH_SAFE(ptr, next, shuns.head)
	{
		struct shun *s = ptr->data;

		if (s->expires == 0 || s->expires > now)
			continue;
		sendto_realops_snomask(SNO_GENERAL, L_ALL, "Shun on %s%s expired", s->soft ? "%" : "", s->mask);
		rb_dlinkDelete(&s->node, &shuns);
		shun_free(s);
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
		shun_save();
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

	/* the host part has to hold something real, so *@* or *@*.* cannot silence the whole network */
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
shun_list(struct Client *source_p)
{
	rb_dlink_node *ptr;
	int n = 0;

	shun_expire(NULL);
	RB_DLINK_FOREACH(ptr, shuns.head)
	{
		struct shun *s = ptr->data;
		char left[64];

		format_left(s->expires, left, sizeof(left));
		sendto_one_notice(source_p, ":SHUN: %s%s (%s, by %s) [%s]", s->soft ? "%" : "", s->mask, left, s->setter, s->reason);
		n++;
	}
	sendto_one_notice(source_p, ":SHUN: %d shun%s", n, n == 1 ? "" : "s");
}

/* ---- the commands ---- */

static void
mo_shun(struct MsgBuf *msgbuf_p, struct Client *client_p, struct Client *source_p, int parc, const char *parv[])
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
		shun_list(source_p);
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
		sendto_one_notice(source_p, ":SHUN: usage: SHUN [+][%%]<nick|user@host|host> [duration] [:reason]  |  SHUN -<user@host|host>");
		return;
	}

	if (strchr(tgt, '@') != NULL)
		rb_strlcpy(mask, tgt, sizeof(mask));
	else if (!remove && (target_p = find_named_person(tgt)) != NULL)
	{
		if (IsOper(target_p) || IsService(target_p))
		{
			sendto_one_notice(source_p, ":SHUN: %s is an oper or a service", target_p->name);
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
		sendto_one_notice(source_p, ":SHUN: mask too long");
		return;
	}

	snprintf(setter, sizeof(setter), "%s", source_p->name);

	if (remove)
	{
		if (shun_find_mask(mask, false) == NULL && shun_find_mask(mask, true) == NULL)
		{
			sendto_one_notice(source_p, ":SHUN: no shun on %s", mask);
			return;
		}
		(void) shun_remove(mask, now, 0, true);
		shun_save();
		sendto_match_servs(source_p, "*", CAP_ENCAP, NOCAPS, "ENCAP * SHUN DEL %s %ld", mask,
				   (long) gone_find(mask)->when);
		sendto_realops_snomask(SNO_GENERAL, L_ALL | L_NETWIDE, "%s removed the shun on %s", get_oper_name(source_p), mask);
		ilog(L_MAIN, "SHUN removed %s by %s", mask, get_oper_name(source_p));
		return;
	}

	if (mask_too_broad(mask))
	{
		sendto_one_notice(source_p, ":SHUN: %s is too broad", mask);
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

	if (!shun_add(mask, soft, expires, now, setter, tmp))
	{
		sendto_one_notice(source_p, ":SHUN: %s is already shunned", mask);
		return;
	}
	shun_save();
	sendto_match_servs(source_p, "*", CAP_ENCAP, NOCAPS, "ENCAP * SHUN ADD %s%s %ld %ld %s :%s", soft ? "%" : "", mask,
			   (long) expires, (long) now, setter, tmp);
	{
		char left[64];

		format_left(expires, left, sizeof(left));
		sendto_realops_snomask(SNO_GENERAL, L_ALL | L_NETWIDE, "%s shunned %s%s (%s) [%s]", get_oper_name(source_p),
				       soft ? "%" : "", mask, left, tmp);
	}
	ilog(L_MAIN, "SHUN added %s by %s [%s]", mask, get_oper_name(source_p), tmp);
}

/* ENCAP * SHUN ADD <[%]mask> <expires> <set> <setter> :reason   |   ENCAP * SHUN DEL <mask> */
static void
me_shun(struct MsgBuf *msgbuf_p, struct Client *client_p, struct Client *source_p, int parc, const char *parv[])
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
		if (shun_add(mask, soft, (time_t) atol(parv[3]), (time_t) atol(parv[4]), parv[5], parv[6]))
		{
			shun_save();
			/* news that reached us from a server (a link just made): pass it on to the rest of our side */
			if (IsServer(source_p))
				sendto_server(client_p, NULL, CAP_TS6 | CAP_ENCAP, NOCAPS, ":%s ENCAP * SHUN ADD %s %s %s %s :%s",
					      use_id(source_p), parv[2], parv[3], parv[4], parv[5], parv[6]);
		}
	}
	else if (!irccmp(parv[1], "DEL") && parc >= 3)
	{
		time_t when = parc > 3 ? (time_t) atol(parv[3]) : rb_current_time();

		if (shun_remove(parv[2], when, 0, true))
			shun_save();
	}
	/* GONE <mask> <when> <until>: a removal replayed to a server that links (older versions ignore it) */
	else if (!irccmp(parv[1], "GONE") && parc >= 5)
	{
		if (strchr(parv[2], '@') == NULL || strlen(parv[2]) > 100)
			return;
		if (shun_remove(parv[2], (time_t) atol(parv[3]), (time_t) atol(parv[4]), false))
		{
			shun_save();
			sendto_server(client_p, NULL, CAP_TS6 | CAP_ENCAP, NOCAPS, ":%s ENCAP * SHUN GONE %s %s %s",
				      use_id(source_p), parv[2], parv[3], parv[4]);
		}
	}
}

static void
tempshun_set(struct Client *target_p, bool on)
{
	rb_dlink_node *ptr, *next;

	RB_DLINK_FOREACH_SAFE(ptr, next, tempshuns.head)
	{
		struct tempshun *t = ptr->data;

		if (t->client != target_p)
			continue;
		if (!on)
		{
			rb_dlinkDelete(&t->node, &tempshuns);
			rb_free(t);
		}
		return;
	}
	if (on)
	{
		struct tempshun *t = rb_malloc(sizeof(*t));

		t->client = target_p;
		rb_dlinkAdd(t, &t->node, &tempshuns);
	}
}

static void
mo_tempshun(struct MsgBuf *msgbuf_p, struct Client *client_p, struct Client *source_p, int parc, const char *parv[])
{
	const char *tgt = parv[1], *reason = parc > 2 && !EmptyString(parv[2]) ? parv[2] : "No reason";
	bool on = true;
	struct Client *target_p;

	if (!HasPrivilege(source_p, "oper:kline"))
	{
		sendto_one(source_p, form_str(ERR_NOPRIVS), me.name, source_p->name, "kline");
		return;
	}
	if (*tgt == '+' || *tgt == '-')
		on = *tgt++ == '+';
	if ((target_p = find_named_person(tgt)) == NULL)
	{
		sendto_one_numeric(source_p, ERR_NOSUCHNICK, form_str(ERR_NOSUCHNICK), tgt);
		return;
	}
	if (on && (IsOper(target_p) || IsService(target_p) || IsExemptKline(target_p)))
	{
		sendto_one_notice(source_p, ":TEMPSHUN: %s cannot be shunned", target_p->name);
		return;
	}

	if (MyClient(target_p))
		tempshun_set(target_p, on);
	else
		sendto_one(target_p, ":%s ENCAP %s TEMPSHUN %c%s :%s", get_id(source_p, target_p), target_p->servptr->name,
			   on ? '+' : '-', get_id(target_p, target_p), reason);

	sendto_realops_snomask(SNO_GENERAL, L_ALL | L_NETWIDE, "%s %s the temporary shun on %s [%s]", get_oper_name(source_p),
			       on ? "set" : "removed", target_p->name, reason);
	ilog(L_MAIN, "TEMPSHUN %c%s by %s [%s]", on ? '+' : '-', target_p->name, get_oper_name(source_p), reason);
}

static void
me_tempshun(struct MsgBuf *msgbuf_p, struct Client *client_p, struct Client *source_p, int parc, const char *parv[])
{
	const char *tgt = parv[1];
	bool on = true;
	struct Client *target_p;

	if (!IsPerson(source_p) || !(IsOper(source_p) || IsService(source_p)))
		return;
	if (*tgt == '+' || *tgt == '-')
		on = *tgt++ == '+';
	if ((target_p = find_person(tgt)) == NULL || !MyClient(target_p))
		return;
	if (on && (IsOper(target_p) || IsService(target_p) || IsExemptKline(target_p)))
		return;
	tempshun_set(target_p, on);
}

/* ---- the effect ---- */

static void
shun_ignore(struct MsgBuf *msgbuf_p, struct Client *client_p, struct Client *source_p, int parc, const char *parv[])
{
	/* nothing, and nothing is sent back: a shunned client learns nothing from what it types */
}

static void
shun_message_handler(void *data_)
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
	if (!is_shunned(c))
		return;
	jail_join(c);	/* no-op unless general::shun_channel is set and they are not in it yet */
	if (!irccmp(cmd, "PING") || !irccmp(cmd, "PONG") || !irccmp(cmd, "ADMIN"))
		return;

	entry->handler = shun_ignore;
	entry->min_para = 0;
}

/* an unknown command from a shunned client gets no "Unknown command" back either */
static void
shun_unknown_command(void *data_)
{
	hook_data *data = data_;

	if (data->client != NULL && MyClient(data->client) && is_shunned(data->client))
		*(int *) data->arg2 = 1;
}

/* opers see "is shunned" in WHOIS (UnrealIRCd shows it to opers too) */
static void
shun_whois(void *data_)
{
	hook_data_client *data = data_;

	if (data->client != NULL && IsOper(data->client) && is_shunned(data->target))
		sendto_one_numeric(data->client, RPL_WHOISSPECIAL, form_str(RPL_WHOISSPECIAL), data->target->name,
				   "is shunned");
}

static void
shun_client_exit(void *data_)
{
	hook_data_client_exit *data = data_;

	if (data->target != NULL && MyClient(data->target))
	{
		jail_forget(data->target);
		tempshun_set(data->target, false);
	}
}

/* a server that links gets the list from us */
static void
shun_server_introduced(void *data_)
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
			sendto_one(target_p, ":%s ENCAP %s SHUN GONE %s %ld %ld", me.id, target_p->name, g->mask,
				   (long) g->when, (long) g->until);
	}

	RB_DLINK_FOREACH(ptr, shuns.head)
	{
		struct shun *s = ptr->data;

		if (s->expires != 0 && s->expires <= now)
			continue;
		sendto_one(target_p, ":%s ENCAP %s SHUN ADD %s%s %ld %ld %s :%s", me.id, target_p->name, s->soft ? "%" : "",
			   s->mask, (long) s->expires, (long) s->set, s->setter, s->reason);
	}
}

static int
modinit(void)
{
	shun_load();
	expire_event = rb_event_add("cn_shun_expire", shun_expire, NULL, 60);
	jail_event = rb_event_add("cn_shun_jail", jail_sweep, NULL, 5);
	add_conf_item("general", "shun_channel", CF_QSTRING, shun_conf_set_channel);
	return 0;
}

static void
moddeinit(void)
{
	rb_dlink_node *ptr, *next;

	rb_event_delete(expire_event);
	rb_event_delete(jail_event);
	remove_conf_item("general", "shun_channel");
	RB_DLINK_FOREACH_SAFE(ptr, next, jailed.head)
		jail_release(ptr->data);
	rb_free(shun_channel);
	shun_channel = NULL;
	RB_DLINK_FOREACH_SAFE(ptr, next, gones.head)
		gone_free(ptr->data);
	RB_DLINK_FOREACH_SAFE(ptr, next, shuns.head)
	{
		rb_dlinkDelete(ptr, &shuns);
		shun_free(ptr->data);
	}
	RB_DLINK_FOREACH_SAFE(ptr, next, tempshuns.head)
	{
		rb_dlinkDelete(ptr, &tempshuns);
		rb_free(ptr->data);
	}
}
