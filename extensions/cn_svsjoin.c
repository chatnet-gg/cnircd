/*
 * cn_svsjoin.c: SVSJOIN <nick> <#channel> and SVSPART <nick> <#channel> [:reason]
 *
 * Lets services put a user into a channel or take them out of it, without any client command involved.
 * The commands arrive as ENCAP * SVSJOIN / ENCAP * SVSPART, so servers without this module just ignore them
 * (the user then stays where they were). Only a services server, or a user on a services server, may send them;
 * anything else is refused and reported to opers.
 *
 * SVSJOIN skips the usual checks (bans, invite only, key, limit, channel count) because it is a staff action.
 * A channel that does not exist yet is created, with the user as its first operator, like a normal JOIN. Only
 * network channels (#) are accepted. Both commands tell opers (snomask +s general) who was moved where, and
 * the user is told they were moved by services, so it is never silent.
 */

#include "stdinc.h"
#include "modules.h"
#include "client.h"
#include "ircd.h"
#include "send.h"
#include "msg.h"
#include "parse.h"
#include "hash.h"
#include "channel.h"
#include "hook.h"
#include "ratelimit.h"
#include "numeric.h"
#include "s_conf.h"
#include "s_newconf.h"
#include "s_serv.h"
#include "snomask.h"
#include "logger.h"

static const char cn_svsjoin_desc[] = "SVSJOIN/SVSPART: services can move a user into or out of a channel.";

static void me_svsjoin(struct MsgBuf *, struct Client *, struct Client *, int, const char **);
static void me_svspart(struct MsgBuf *, struct Client *, struct Client *, int, const char **);

struct Message svsjoin_msgtab = {
	"SVSJOIN", 0, 0, 0, 0,
	{mg_ignore, mg_ignore, mg_ignore, mg_ignore, {me_svsjoin, 3}, mg_ignore}
};

struct Message svspart_msgtab = {
	"SVSPART", 0, 0, 0, 0,
	{mg_ignore, mg_ignore, mg_ignore, mg_ignore, {me_svspart, 3}, mg_ignore}
};

mapi_clist_av1 cn_svsjoin_clist[] = { &svsjoin_msgtab, &svspart_msgtab, NULL };

DECLARE_MODULE_AV2(cn_svsjoin, NULL, NULL, cn_svsjoin_clist, NULL, NULL, NULL, NULL, cn_svsjoin_desc);

/* the sender must be a services server, or a user on one */
static bool
from_services(struct Client *source_p, const char *what)
{
	struct Client *srv = IsServer(source_p) ? source_p : source_p->servptr;

	if (srv != NULL && (srv->flags & FLAGS_SERVICE))
		return true;

	sendto_realops_snomask(SNO_GENERAL, L_ALL,
		"Non-service server %s attempting to execute services-only command %s",
		srv != NULL ? srv->name : source_p->name, what);
	return false;
}

/*
 * me_svsjoin
 *   parv[1] = nick or UID of the user
 *   parv[2] = channel
 */
static void
me_svsjoin(struct MsgBuf *msgbuf_p, struct Client *client_p, struct Client *source_p,
	int parc, const char *parv[])
{
	struct Client *target_p;
	struct Channel *chptr;
	bool isnew = false;
	int flags = 0;
	const char *name = parv[2];
	const char *modes;

	if (!from_services(source_p, "SVSJOIN"))
		return;

	/* ENCAP goes to every server: only the one the user is on acts on it */
	if ((target_p = find_person(parv[1])) == NULL || !MyClient(target_p))
		return;

	if (*name != '#' || !check_channel_name(name) || strlen(name) > CHANNELLEN)
		return;

	if ((chptr = find_channel(name)) != NULL && find_channel_membership(chptr, target_p) != NULL)
		return;

	if (chptr == NULL)
	{
		chptr = get_or_create_channel(target_p, name, &isnew);
		if (chptr == NULL)
			return;
		flags = CHFL_CHANOP;
	}

	add_user_to_channel(chptr, target_p, flags);
	credit_client_join(target_p);
	send_channel_join(chptr, target_p);

	if (flags & CHFL_CHANOP)
	{
		chptr->channelts = rb_current_time();
		chptr->mode.mode |= ConfigChannel.autochanmodes;
		modes = channel_modes(chptr, &me);

		sendto_channel_local(&me, ONLY_CHANOPS, chptr, ":%s MODE %s %s",
				     me.name, chptr->chname, modes);
		sendto_server(client_p, chptr, CAP_TS6, NOCAPS, ":%s SJOIN %ld %s %s :@%s",
			      me.id, (long) chptr->channelts, chptr->chname, modes, target_p->id);
	}
	else
	{
		sendto_server(client_p, chptr, CAP_TS6, NOCAPS, ":%s JOIN %ld %s +",
			      use_id(target_p), (long) chptr->channelts, chptr->chname);
	}

	del_invite(chptr, target_p);

	if (chptr->topic != NULL)
	{
		sendto_one(target_p, form_str(RPL_TOPIC), me.name, target_p->name, chptr->chname, chptr->topic);
		sendto_one(target_p, form_str(RPL_TOPICWHOTIME), me.name, target_p->name, chptr->chname,
			   chptr->topic_info, (long long) chptr->topic_time);
	}

	if (NotClientCapable(target_p, CLICAP_NO_IMPLICIT_NAMES))
		channel_member_names(chptr, target_p, 1);

	sendto_one_notice(target_p, ":*** Services have put you in %s", chptr->chname);
	sendto_realops_snomask(SNO_GENERAL, L_ALL, "Services forced %s into %s", target_p->name, chptr->chname);
}

/*
 * me_svspart
 *   parv[1] = nick or UID of the user
 *   parv[2] = channel
 *   parv[3] = optional reason
 */
static void
me_svspart(struct MsgBuf *msgbuf_p, struct Client *client_p, struct Client *source_p,
	int parc, const char *parv[])
{
	struct Client *target_p;
	struct Channel *chptr;
	struct membership *msptr;
	const char *reason = "Removed by services";

	if (!from_services(source_p, "SVSPART"))
		return;

	if ((target_p = find_person(parv[1])) == NULL || !MyClient(target_p))
		return;

	if ((chptr = find_channel(parv[2])) == NULL)
		return;

	if ((msptr = find_channel_membership(chptr, target_p)) == NULL)
		return;

	if (parc > 3 && !EmptyString(parv[3]))
		reason = parv[3];

	sendto_server(client_p, chptr, CAP_TS6, NOCAPS, ":%s PART %s :%s",
		      use_id(target_p), chptr->chname, reason);
	sendto_channel_local(target_p, ALL_MEMBERS, chptr, ":%s!%s@%s PART %s :%s",
			     target_p->name, target_p->username, target_p->host, chptr->chname, reason);

	sendto_realops_snomask(SNO_GENERAL, L_ALL, "Services removed %s from %s", target_p->name, chptr->chname);
	sendto_one_notice(target_p, ":*** Services have removed you from %s", chptr->chname);
	remove_user_from_channel(msptr);
}
