/*
 * cn_swhois.c: extra lines in /WHOIS for a named operator
 *
 *   swhois "<operator block name>" {
 *           title = "is a Server and Services Administrator";
 *           line = "is on call this week";
 *   };
 *
 * Every line is shown to whoever does a /WHOIS on an operator who is using that operator{} block, right after
 * the usual lines, as a 320 numeric (the same one "is jailed" and "is hiding their idle time" use). The lines
 * are read on every rehash. "title" is optional and replaces the oper line (313) everybody sees; viewers
 * who see "is opered as ..." keep seeing that. Lines may carry colour codes. The server answering the WHOIS
 * uses its own blocks (the operator block name travels with the oper), so put them on every server.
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

static const char cn_swhois_desc[] = "Extra /WHOIS lines for a named operator (swhois blocks).";

#define SWHOIS_MAX_LINES 4

struct swhois
{
	char *oper;
	char *title;
	char *lines[SWHOIS_MAX_LINES];
	int nlines;
	rb_dlink_node node;
};

static rb_dlink_list swhois_list;
static struct swhois *cur_entry;

static int swhois_begin(struct TopConf *, const char *);
static int swhois_end(struct TopConf *);
static void swhois_set_line(void *);
static void swhois_set_title(void *);
static void swhois_operstring(void *);
static void swhois_reset(void *);
static void swhois_whois(void *);

struct ConfEntry swhois_table[] = {
	{ "line", CF_QSTRING, swhois_set_line, 0, NULL },
	{ "title", CF_QSTRING, swhois_set_title, 0, NULL },
	{ "\0", 0, NULL, 0, NULL }
};

mapi_hfn_list_av1 cn_swhois_hfnlist[] = {
	{ "conf_read_start", swhois_reset },
	{ "doing_whois", swhois_whois },
	{ "doing_whois_global", swhois_whois },
	{ "doing_whois_operstring", swhois_operstring },
	{ NULL, NULL }
};

static int swhois_modinit(void);
static void swhois_moddeinit(void);

DECLARE_MODULE_AV2(cn_swhois, swhois_modinit, swhois_moddeinit, NULL, NULL, cn_swhois_hfnlist, NULL, NULL,
		   cn_swhois_desc);

static void
swhois_free(struct swhois *s)
{
	int i;

	for (i = 0; i < s->nlines; i++)
		rb_free(s->lines[i]);
	rb_free(s->oper);
	rb_free(s->title);
	rb_free(s);
}

static void
swhois_clear(void)
{
	rb_dlink_node *ptr, *next;

	RB_DLINK_FOREACH_SAFE(ptr, next, swhois_list.head)
	{
		struct swhois *s = ptr->data;

		rb_dlinkDelete(&s->node, &swhois_list);
		swhois_free(s);
	}
}

static void
swhois_reset(void *unused)
{
	swhois_clear();
}

static int
swhois_begin(struct TopConf *tc, const char *name)
{
	if (cur_entry != NULL)
		swhois_free(cur_entry);
	cur_entry = rb_malloc(sizeof(*cur_entry));
	cur_entry->oper = EmptyString(name) ? NULL : rb_strdup(name);
	return 0;
}

static void
swhois_set_line(void *data)
{
	if (cur_entry == NULL)
		return;
	if (cur_entry->nlines >= SWHOIS_MAX_LINES)
	{
		conf_report_error("swhois: at most %d lines per block, extra line ignored.", SWHOIS_MAX_LINES);
		return;
	}
	cur_entry->lines[cur_entry->nlines++] = rb_strdup((const char *) data);
}

static void
swhois_set_title(void *data)
{
	if (cur_entry == NULL)
		return;
	rb_free(cur_entry->title);
	cur_entry->title = rb_strdup((const char *) data);
}

static int
swhois_end(struct TopConf *tc)
{
	struct swhois *s = cur_entry;

	cur_entry = NULL;
	if (s == NULL)
		return 0;
	if (EmptyString(s->oper) || (s->nlines == 0 && EmptyString(s->title)))
	{
		conf_report_error("Ignoring swhois block -- it needs a name (the operator block) and a title or a line = \"...\";");
		swhois_free(s);
		return 0;
	}
	rb_dlinkAdd(s, &s->node, &swhois_list);
	return 0;
}

static void
swhois_whois(void *data_)
{
	hook_data_client *data = data_;
	struct Client *target = data->target;
	rb_dlink_node *ptr;
	int i;

	if (data->client == NULL || target == NULL || !IsOper(target) || target->user == NULL ||
			target->user->opername == NULL)
		return;

	RB_DLINK_FOREACH(ptr, swhois_list.head)
	{
		struct swhois *s = ptr->data;

		if (irccmp(s->oper, target->user->opername))
			continue;
		for (i = 0; i < s->nlines; i++)
			sendto_one_numeric(data->client, RPL_WHOISSPECIAL, form_str(RPL_WHOISSPECIAL), target->name,
					   s->lines[i]);
	}
}

static void
swhois_operstring(void *data_)
{
	hook_data_whois_operstring *data = data_;
	struct Client *target = data->target;
	rb_dlink_node *ptr;

	if (target->user == NULL || target->user->opername == NULL)
		return;

	RB_DLINK_FOREACH(ptr, swhois_list.head)
	{
		struct swhois *s = ptr->data;

		if (!EmptyString(s->title) && !irccmp(s->oper, target->user->opername))
			data->operstring = s->title;
	}
}

static int
swhois_modinit(void)
{
	add_top_conf("swhois", swhois_begin, swhois_end, swhois_table);
	return 0;
}

static void
swhois_moddeinit(void)
{
	remove_top_conf((char *) "swhois");
	swhois_clear();
}
