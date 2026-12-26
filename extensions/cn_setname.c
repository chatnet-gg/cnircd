/*
 * cn_setname.c: SETNAME :<realname>   (IRCv3 setname)
 *
 * Changes the realname without reconnecting. Members of common channels who asked for the setname capability get
 *     :nick!user@host SETNAME :new name
 * and so does the user. Other servers are told by ENCAP * SETNAME; a server without this module passes it on and
 * keeps showing the old realname.
 *
 * Refused when the new realname is X-lined, when the user is banned or quieted on a channel they are in (the change
 * would reach that channel: the same rule as for a nick change), and after 2 changes in a minute. Opers are not
 * limited, kline-exempt users are not checked against X-lines.
 */

#include "stdinc.h"
#include "modules.h"
#include "client.h"
#include "ircd.h"
#include "send.h"
#include "msg.h"
#include "parse.h"
#include "channel.h"
#include "s_conf.h"
#include "s_newconf.h"
#include "s_serv.h"
#include "supported.h"

#define SETNAME_MAX 2		/* changes ... */
#define SETNAME_WINDOW 60	/* ... in this many seconds */

static const char cn_setname_desc[] = "SETNAME: change the realname without reconnecting (IRCv3 setname).";

static void m_setname(struct MsgBuf *, struct Client *, struct Client *, int, const char **);
static void me_setname(struct MsgBuf *, struct Client *, struct Client *, int, const char **);
static void setname_exit(void *);

static uint64_t CLICAP_SETNAME;

struct Message setname_msgtab = {
	"SETNAME", 0, 0, 0, 0,
	{mg_unreg, {m_setname, 2}, mg_ignore, mg_ignore, {me_setname, 2}, {m_setname, 2}}
};

mapi_clist_av1 cn_setname_clist[] = { &setname_msgtab, NULL };
mapi_cap_list_av2 cn_setname_caps[] = {
	{ MAPI_CAP_CLIENT, "setname", NULL, &CLICAP_SETNAME },
	{ 0, NULL, NULL, NULL },
};
mapi_hfn_list_av1 cn_setname_hfnlist[] = {
	{ "client_exit", (hookfn) setname_exit },
	{ NULL, NULL }
};

/* who changed recently, local users only */
struct recent
{
	rb_dlink_node node;
	struct Client *client;
	time_t start;
	int count;
};
static rb_dlink_list recents;

static char namelen[8];

static struct recent *
recent_find(struct Client *c)
{
	rb_dlink_node *ptr;

	RB_DLINK_FOREACH(ptr, recents.head)
	{
		struct recent *r = ptr->data;

		if (r->client == c)
			return r;
	}
	return NULL;
}

static void
recent_free(struct recent *r)
{
	rb_dlinkDelete(&r->node, &recents);
	rb_free(r);
}

static void
setname_exit(void *data_)
{
	hook_data_client_exit *data = data_;
	struct recent *r = recent_find(data->target);

	if (r != NULL)
		recent_free(r);
}

static int
modinit(void)
{
	snprintf(namelen, sizeof(namelen), "%d", REALLEN);
	add_isupport("NAMELEN", isupport_string, namelen);
	return 0;
}

static void
moddeinit(void)
{
	rb_dlink_node *ptr, *next;

	delete_isupport("NAMELEN");
	RB_DLINK_FOREACH_SAFE(ptr, next, recents.head)
		recent_free(ptr->data);
}

DECLARE_MODULE_AV2(cn_setname, modinit, moddeinit, cn_setname_clist, NULL, cn_setname_hfnlist, cn_setname_caps, NULL, cn_setname_desc);

static void
setname_apply(struct Client *target_p, const char *name)
{
	rb_strlcpy(target_p->info, name, sizeof(target_p->info));
	/* $r bans look at the realname */
	invalidate_bancache_user(target_p);
	sendto_common_channels_local(target_p, CLICAP_SETNAME, NOCAPS, ":%s!%s@%s SETNAME :%s",
				     target_p->name, target_p->username, target_p->host, target_p->info);
}

static void
setname_fail(struct Client *source_p, const char *code, const char *text)
{
	sendto_one(source_p, ":%s FAIL SETNAME %s :%s", me.name, code, text);
}

static void
m_setname(struct MsgBuf *msgbuf_p, struct Client *client_p, struct Client *source_p, int parc, const char *parv[])
{
	char name[BUFSIZE];
	struct recent *r = NULL;
	struct Channel *chptr;
	int i;

	/* "SETNAME :a name" is the protocol; join the words of one typed without the colon */
	rb_strlcpy(name, parv[1], sizeof(name));
	for (i = 2; i < parc && parv[i] != NULL; i++)
	{
		rb_strlcat(name, " ", sizeof(name));
		rb_strlcat(name, parv[i], sizeof(name));
	}

	if (EmptyString(name) || strlen(name) > REALLEN)
	{
		setname_fail(source_p, "INVALID_REALNAME", "The realname is empty or too long");
		return;
	}
	if (!strcmp(name, source_p->info))
		return;

	if (!IsOper(source_p))
	{
		r = recent_find(source_p);
		if (r != NULL && rb_current_time() - r->start >= SETNAME_WINDOW)
		{
			recent_free(r);
			r = NULL;
		}
		if (r != NULL && r->count >= SETNAME_MAX)
		{
			setname_fail(source_p, "CANNOT_CHANGE_REALNAME", "Too many changes, wait a minute");
			return;
		}
	}
	if (!IsExemptKline(source_p) && find_xline(name, 1) != NULL)
	{
		setname_fail(source_p, "CANNOT_CHANGE_REALNAME", "That realname is not allowed here");
		return;
	}
	if ((chptr = find_bannickchange_channel(source_p)) != NULL)
	{
		sendto_one(source_p, ":%s FAIL SETNAME CANNOT_CHANGE_REALNAME :You are banned or quieted on %s", me.name, chptr->chname);
		return;
	}

	if (!IsOper(source_p))
	{
		if (r == NULL)
		{
			r = rb_malloc(sizeof(*r));
			r->client = source_p;
			r->start = rb_current_time();
			rb_dlinkAdd(r, &r->node, &recents);
		}
		r->count++;
	}

	setname_apply(source_p, name);
	/* in no channel the line above already reached the user; either way exactly once */
	sendto_match_servs(source_p, "*", CAP_ENCAP, NOCAPS, "ENCAP * SETNAME :%s", source_p->info);
}

/* ENCAP * SETNAME :name, from the user's own server, which did the checks */
static void
me_setname(struct MsgBuf *msgbuf_p, struct Client *client_p, struct Client *source_p, int parc, const char *parv[])
{
	if (!IsPerson(source_p) || EmptyString(parv[1]))
		return;
	setname_apply(source_p, parv[1]);
}
