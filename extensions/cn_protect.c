/*
 * cn_protect: operators named in a protect{} block cannot be KILLed by other operators.
 *
 *   protect "admin" { kill = yes; };
 *
 * The block name is the operator{} block name (the "opername" a user gets when they /OPER up), the same
 * key swhois{} uses, so it also works for an operator who is connected to another server.
 *
 * Like no_kill_services this checks the "can_kill" hook, which only runs on the server the killing
 * operator is connected to: load it, and the same protect{} blocks, on every server.
 *
 * An operator may still KILL a connection of their own (same operator block), e.g. a ghost.
 */

#include "stdinc.h"
#include "modules.h"
#include "hook.h"
#include "client.h"
#include "ircd.h"
#include "send.h"
#include "numeric.h"
#include "s_conf.h"
#include "newconf.h"
#include "match.h"

static const char cn_protect_desc[] = "Operators named in a protect{} block cannot be KILLed by other operators.";

struct protect
{
	char *oper;
	int kill;
	rb_dlink_node node;
};

static rb_dlink_list protect_list;
static struct protect *cur_entry;

static int protect_begin(struct TopConf *, const char *);
static int protect_end(struct TopConf *);
static void protect_set_kill(void *);
static void protect_reset(void *);
static void protect_can_kill(void *);

struct ConfEntry protect_table[] = {
	{ "kill", CF_YESNO, protect_set_kill, 0, NULL },
	{ "\0", 0, NULL, 0, NULL }
};

mapi_hfn_list_av1 cn_protect_hfnlist[] = {
	{ "conf_read_start", protect_reset },
	{ "can_kill", protect_can_kill },
	{ NULL, NULL }
};

static int protect_modinit(void);
static void protect_moddeinit(void);

DECLARE_MODULE_AV2(cn_protect, protect_modinit, protect_moddeinit, NULL, NULL, cn_protect_hfnlist, NULL, NULL,
		   cn_protect_desc);

static void
protect_free(struct protect *p)
{
	rb_free(p->oper);
	rb_free(p);
}

static void
protect_clear(void)
{
	rb_dlink_node *ptr, *next;

	RB_DLINK_FOREACH_SAFE(ptr, next, protect_list.head)
	{
		struct protect *p = ptr->data;

		rb_dlinkDelete(&p->node, &protect_list);
		protect_free(p);
	}
}

static void
protect_reset(void *unused)
{
	protect_clear();
}

static int
protect_begin(struct TopConf *tc, const char *name)
{
	if (cur_entry != NULL)
		protect_free(cur_entry);
	cur_entry = rb_malloc(sizeof(*cur_entry));
	cur_entry->oper = EmptyString(name) ? NULL : rb_strdup(name);
	return 0;
}

static void
protect_set_kill(void *data)
{
	if (cur_entry == NULL)
		return;
	cur_entry->kill = *(int *) data;
}

static int
protect_end(struct TopConf *tc)
{
	struct protect *p = cur_entry;

	cur_entry = NULL;
	if (p == NULL)
		return 0;
	if (EmptyString(p->oper))
	{
		conf_report_error("Ignoring protect block -- it needs a name (the operator block), e.g. protect \"admin\" { kill = yes; };");
		protect_free(p);
		return 0;
	}
	rb_dlinkAdd(p, &p->node, &protect_list);
	return 0;
}

static void
protect_can_kill(void *vdata)
{
	hook_data_client_approval *data = (hook_data_client_approval *) vdata;
	struct Client *target = data->target;
	rb_dlink_node *ptr;

	if (!MyClient(data->client) || !data->approved)
		return;
	if (target == NULL || !IsOper(target) || target->user == NULL || target->user->opername == NULL)
		return;
	/* one's own other connection (a ghost) is fine */
	if (data->client == target ||
	    (data->client->user != NULL && data->client->user->opername != NULL &&
	     !irccmp(data->client->user->opername, target->user->opername)))
		return;

	RB_DLINK_FOREACH(ptr, protect_list.head)
	{
		struct protect *p = ptr->data;

		if (!p->kill || irccmp(p->oper, target->user->opername))
			continue;

		sendto_one_numeric(data->client, ERR_ISCHANSERVICE,
				"KILL %s :You can not kill a god", target->name);
		sendto_realops_snomask(SNO_GENERAL, L_ALL,
				"%s tried to KILL protected operator %s", get_oper_name(data->client), target->name);
		data->approved = 0;
		return;
	}
}

static int
protect_modinit(void)
{
	add_top_conf("protect", protect_begin, protect_end, protect_table);
	return 0;
}

static void
protect_moddeinit(void)
{
	remove_top_conf((char *) "protect");
	protect_clear();
	if (cur_entry != NULL)
	{
		protect_free(cur_entry);
		cur_entry = NULL;
	}
}
