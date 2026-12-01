/*
 * cn_saslop.c: become an operator by logging in to a services account, no /OPER and no password
 *
 *   saslop "<account>" { oper = "<name of an operator{} block>"; };
 *
 * When an account is set on a user of THIS server (SASL during the connection, IDENTIFY, anything that logs
 * the user in) and a saslop entry exists for that account, the user is opered up with the named operator{}
 * block, the same as if they had typed /OPER <block> with the right password. The block's password is not asked
 * for; everything else still counts:
 *
 *   - the connection must be TLS (general::saslop_require_tls, default yes);
 *   - the block's user@host mask must match the user, like for /OPER;
 *   - if the block has a fingerprint, the client certificate has to match it;
 *   - a user who is already an oper is left alone.
 *
 * So a stolen services account is not enough on its own: the user still has to come from an allowed host over
 * TLS (and with the right certificate when the block asks for one). A listed account that logs in but does not
 * become an oper is announced to the opers with the reason, so a failure is never silent. Logging out of the
 * account does not take the user's oper status away, the same as /OPER.
 *
 * It runs on the server the user is connected to, so every server that should grant it needs the saslop entry
 * and the operator{} block it points to. An account name is matched without regard to case.
 */

#include "stdinc.h"
#include "modules.h"
#include "hook.h"
#include "client.h"
#include "ircd.h"
#include "send.h"
#include "s_conf.h"
#include "s_newconf.h"
#include "s_user.h"
#include "newconf.h"
#include "snomask.h"
#include "logger.h"
#include "match.h"

static const char cn_saslop_desc[] = "Become an operator by logging in to a services account (saslop blocks).";

struct saslop
{
	char *account;
	char *oper;
	rb_dlink_node node;
};

static rb_dlink_list saslops;
static struct saslop *cur_entry;
static int require_tls = 1;

static int saslop_begin(struct TopConf *, const char *);
static int saslop_end(struct TopConf *);
static void saslop_set_oper(void *);
static void saslop_reset(void *);
static void saslop_account_change(void *);
static void saslop_introduce(void *);

struct ConfEntry saslop_table[] = {
	{ "oper", CF_QSTRING, saslop_set_oper, 0, NULL },
	{ "\0", 0, NULL, 0, NULL }
};

mapi_hfn_list_av1 cn_saslop_hfnlist[] = {
	{ "conf_read_start", saslop_reset },
	{ "account_change", saslop_account_change },
	{ "introduce_client", saslop_introduce },
	{ NULL, NULL }
};

static void saslop_conf_set_require_tls(void *);
static int saslop_modinit(void);
static void saslop_moddeinit(void);

DECLARE_MODULE_AV2(cn_saslop, saslop_modinit, saslop_moddeinit, NULL, NULL, cn_saslop_hfnlist, NULL, NULL,
		   cn_saslop_desc);

static void
saslop_free(struct saslop *s)
{
	rb_free(s->account);
	rb_free(s->oper);
	rb_free(s);
}

static void
saslop_clear(void)
{
	rb_dlink_node *ptr, *next;

	RB_DLINK_FOREACH_SAFE(ptr, next, saslops.head)
	{
		struct saslop *s = ptr->data;

		rb_dlinkDelete(&s->node, &saslops);
		saslop_free(s);
	}
}

static void
saslop_reset(void *unused)
{
	saslop_clear();
	require_tls = 1;
}

static int
saslop_begin(struct TopConf *tc, const char *name)
{
	if (cur_entry != NULL)
		saslop_free(cur_entry);
	cur_entry = rb_malloc(sizeof(*cur_entry));
	cur_entry->account = EmptyString(name) ? NULL : rb_strdup(name);
	return 0;
}

static void
saslop_set_oper(void *data)
{
	if (cur_entry == NULL)
		return;
	rb_free(cur_entry->oper);
	cur_entry->oper = rb_strdup((const char *) data);
}

static int
saslop_end(struct TopConf *tc)
{
	struct saslop *s = cur_entry;

	cur_entry = NULL;
	if (s == NULL)
		return 0;
	if (EmptyString(s->account) || EmptyString(s->oper))
	{
		conf_report_error("Ignoring saslop block -- it needs a name (the account) and oper = \"<operator block>\".");
		saslop_free(s);
		return 0;
	}
	rb_dlinkAdd(s, &s->node, &saslops);
	return 0;
}

static void
saslop_conf_set_require_tls(void *data)
{
	require_tls = *(int *) data;
}

static struct saslop *
saslop_find(const char *account)
{
	rb_dlink_node *ptr;

	RB_DLINK_FOREACH(ptr, saslops.head)
	{
		struct saslop *s = ptr->data;

		if (!irccmp(s->account, account))
			return s;
	}
	return NULL;
}

static void
saslop_say_failure(struct Client *c, const char *account, const char *why)
{
	sendto_realops_snomask(SNO_GENERAL, L_NETWIDE,
			       "Account %s logged in as %s (%s@%s) but did not become an operator: %s",
			       account, c->name, c->username, c->host, why);
	ilog(L_FOPER, "FAILED SASLOP (%s) by (%s!%s@%s) (%s) -- %s", account, c->name, c->username, c->host,
	     c->sockhost, why);
}

static void
saslop_apply(struct Client *c)
{
	struct saslop *s;
	struct oper_conf *oper_p;
	const char *account;

	if (c == NULL || !MyClient(c) || !IsPerson(c) || IsOper(c) || c->user == NULL || EmptyString(c->user->suser))
		return;

	account = c->user->suser;
	if ((s = saslop_find(account)) == NULL)
		return;

	if (require_tls && !IsSecureClient(c))
	{
		saslop_say_failure(c, account, "not a TLS connection");
		return;
	}

	oper_p = find_oper_conf(c->username, c->orighost, c->sockhost, s->oper);
	if (oper_p == NULL)
	{
		saslop_say_failure(c, account, "user@host does not match, or no such operator block");
		return;
	}

	if (IsOperConfNeedSSL(oper_p) && !IsSecureClient(c))
	{
		saslop_say_failure(c, account, "the operator block needs TLS");
		return;
	}

	if (oper_p->certfp != NULL && (c->certfp == NULL || rb_strcasecmp(c->certfp, oper_p->certfp)))
	{
		saslop_say_failure(c, account, "client certificate fingerprint mismatch");
		return;
	}

	oper_up(c, oper_p);
	ilog(L_OPERED, "SASLOP %s (account %s) by %s!%s@%s (%s)", s->oper, account, c->name, c->username, c->host,
	     c->sockhost);
}

static void
saslop_account_change(void *data_)
{
	hook_cdata *data = data_;

	saslop_apply(data->client);
}

/* an account set during registration (SASL) is only seen here: the user is not a person yet when it is set */
static void
saslop_introduce(void *data_)
{
	hook_data_client *data = data_;

	saslop_apply(data->target);
}

static int
saslop_modinit(void)
{
	if (find_top_conf("saslop") != NULL)
	{
		ierror("cn_saslop: a top conf block named saslop already exists, unloading extension");
		return -1;
	}
	add_top_conf("saslop", saslop_begin, saslop_end, saslop_table);
	add_conf_item("general", "saslop_require_tls", CF_YESNO, saslop_conf_set_require_tls);
	return 0;
}

static void
saslop_moddeinit(void)
{
	remove_top_conf((char *) "saslop");
	remove_conf_item("general", "saslop_require_tls");
	if (cur_entry != NULL)
	{
		saslop_free(cur_entry);
		cur_entry = NULL;
	}
	saslop_clear();
}
