/*
 * cnircd: cn_history.c: channel history (channel mode +H)
 *
 * Copyright (c) 2026 abcX, ChatNet
 *
 * Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice is present in all copies.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
 * WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
 * DISCLAIMED. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT,
 * INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
 * (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
 * SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT,
 * STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING
 * IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 *
 * Implements the IRCv3 draft/chathistory extension for channels:
 * https://ircv3.net/specs/extensions/chathistory
 *
 *  - only channels with +H keep history, never while +s or +p;
 *  - history lives in memory only, nothing is written to disk;
 *  - only members of a channel can read its history;
 *  - private messages are never stored;
 *  - clients without draft/chathistory but with server-time get the most
 *    recent lines when they join; draft/chathistory clients ask for them.
 *
 * Messages of +H channels reach every server, so each one can serve them.
 * A server that was restarted or split has nothing from before that.
 * Message ids need tag_message_id loaded.
 */

#include "stdinc.h"
#include "modules.h"
#include "hook.h"
#include "client.h"
#include "ircd.h"
#include "send.h"
#include "s_conf.h"
#include "s_serv.h"
#include "s_user.h"
#include "numeric.h"
#include "chmode.h"
#include "channel.h"
#include "hash.h"
#include "match.h"
#include "msg.h"
#include "batch.h"
#include "capability.h"
#include "supported.h"

#define HISTORY_LINES		100		/* kept per channel, and the CHATHISTORY limit */
#define HISTORY_JOIN_LINES	20		/* sent on join */
#define HISTORY_MAX_AGE		(24 * 60 * 60)
#define HISTORY_CHANNELS	500		/* bounds the memory a server can spend */
#define STAMPLEN		25		/* YYYY-MM-DDThh:mm:ss.sssZ */

struct line
{
	rb_dlink_node node;
	time_t received;
	char stamp[STAMPLEN];
	char *msgid;
	char *source;
	char *account;
	const char *command;
	char *text;
};

struct history
{
	char name[CHANNELLEN + 1];
	struct Channel *chptr;
	rb_dlink_list lines;		/* oldest first */
};

/* a position between two lines of a history */
struct selector
{
	int before;			/* lines [0, before) are older */
	int after;			/* lines [after, n) are newer */
};

static const char cn_history_desc[] =
	"Channel history: channel mode +H and the IRCv3 draft/chathistory extension";

static rb_dictionary *histories;
static struct ev_entry *expire_ev;
static unsigned int mode_history;
static uint64_t CLICAP_CHATHISTORY;

static void hook_stamp(void *);
static void hook_store(void *);
static void hook_join(void *);
static void hook_destroy(void *);
static void m_chathistory(struct MsgBuf *, struct Client *, struct Client *, int, const char **);

static struct Message chathistory_msgtab = {
	"CHATHISTORY", 0, 0, 0, 0,
	{mg_unreg, {m_chathistory, 0}, mg_ignore, mg_ignore, mg_ignore, {m_chathistory, 0}}
};

mapi_clist_av1 cn_history_clist[] = { &chathistory_msgtab, NULL };

mapi_hfn_list_av1 cn_history_hfnlist[] = {
	{ "privmsg_channel", hook_stamp },
	{ "privmsg_channel_delivered", hook_store },
	{ "channel_join", hook_join },
	{ "channel_destroy", hook_destroy },
	{ NULL, NULL }
};

mapi_cap_list_av2 cn_history_cap_list[] = {
	{ MAPI_CAP_CLIENT, "draft/chathistory", NULL, &CLICAP_CHATHISTORY },
	{ 0, NULL, NULL, NULL }
};

static bool
history_allowed(const struct Channel *chptr)
{
	return (chptr->mode.mode & mode_history) != 0 &&
		(chptr->mode.mode & (MODE_SECRET | MODE_PRIVATE)) == 0;
}

/*
 * Clients page through history by timestamp, so no two stamps made here may
 * be equal: lines of a burst would be skipped. Hence the 1 ms steps.
 */
static void
format_stamp(char *buf, size_t len)
{
	static long long last;
	struct timeval tv;
	char base[STAMPLEN];
	long long now;
	time_t sec;

	rb_gettimeofday(&tv, NULL);
	now = (long long)tv.tv_sec * 1000 + tv.tv_usec / 1000;
	if (now <= last)
		now = last + 1;
	last = now;

	sec = now / 1000;
	strftime(base, sizeof(base), "%Y-%m-%dT%H:%M:%S", gmtime(&sec));
	snprintf(buf, len, "%s.%03uZ", base, (unsigned int)(now % 1000));
}

static bool
valid_stamp(const char *s)
{
	static const char shape[] = "dddd-dd-ddTdd:dd:dd.dddZ";
	size_t i;

	for (i = 0; shape[i] != '\0'; i++)
	{
		if (shape[i] == 'd' ? !IsDigit(s[i]) : s[i] != shape[i])
			return false;
	}
	return s[i] == '\0';
}

static void
free_line(struct history *h, struct line *l)
{
	rb_dlinkDelete(&l->node, &h->lines);
	rb_free(l->msgid);
	rb_free(l->source);
	rb_free(l->account);
	rb_free(l->text);
	rb_free(l);
}

static void
free_history(struct history *h)
{
	while (h->lines.head != NULL)
		free_line(h, h->lines.head->data);
	rb_free(h);
}

static void
drop_history(struct history *h)
{
	rb_dictionary_delete(histories, h->name);
	free_history(h);
}

static void
expire_lines(struct history *h)
{
	time_t oldest = rb_current_time() - HISTORY_MAX_AGE;
	rb_dlink_node *ptr, *next;

	RB_DLINK_FOREACH_SAFE(ptr, next, h->lines.head)
	{
		struct line *l = ptr->data;

		if (l->received < oldest)
			free_line(h, l);
	}
}

/* the history of a channel that may be read right now, or NULL */
static struct history *
get_history(struct Channel *chptr)
{
	struct history *h = rb_dictionary_retrieve(histories, chptr->chname);

	if (h == NULL)
		return NULL;

	if (h->chptr != chptr || !history_allowed(chptr))
	{
		drop_history(h);
		return NULL;
	}

	expire_lines(h);
	return h;
}

static void
expire_histories(void *unused)
{
	rb_dictionary_iter iter;
	struct history *h;
	rb_dlink_list dead = { 0 };
	rb_dlink_node *ptr, *next;

	RB_DICTIONARY_FOREACH(h, &iter, histories)
	{
		expire_lines(h);
		if (!history_allowed(h->chptr) || h->lines.head == NULL)
			rb_dlinkAddAlloc(h, &dead);
	}

	RB_DLINK_FOREACH_SAFE(ptr, next, dead.head)
	{
		drop_history(ptr->data);
		rb_dlinkDestroy(ptr, &dead);
	}
}

/* give our own users' lines a time tag, so every server stores the same one */
static void
hook_stamp(void *data_)
{
	hook_data_privmsg_channel *data = data_;
	/* static: the message is sent after this hook has returned */
	static char stamp[STAMPLEN];

	if (data->msgbuf == NULL || data->source_p == NULL || !MyClient(data->source_p))
		return;
	if (data->msgtype != MESSAGE_TYPE_PRIVMSG && data->msgtype != MESSAGE_TYPE_NOTICE)
		return;
	if (!history_allowed(data->chptr) || msgbuf_get_tag(data->msgbuf, "time") != NULL)
		return;

	format_stamp(stamp, sizeof(stamp));
	msgbuf_append_tag(data->msgbuf, "time", stamp, capability_get(cli_capindex, "server-time", NULL));
}

/*
 * A channel message normally goes only towards servers that have members.
 * With +H every server keeps history, so pass it on to the other links too.
 * Each of them does the same, which covers the whole tree once.
 */
static void
relay_to_other_links(const hook_data_privmsg_channel *data, const char *command)
{
	struct Client *source_p = data->source_p;
	rb_dlink_node *ptr, *mptr;

	if (*data->chptr->chname != '#')
		return;

	RB_DLINK_FOREACH(ptr, serv_list.head)
	{
		struct Client *server_p = ptr->data;
		bool reached = false;

		/* services must not see channels they are not in */
		if (server_p == source_p->from || (server_p->flags & FLAGS_SERVICE) != 0)
			continue;

		RB_DLINK_FOREACH(mptr, data->chptr->members.head)
		{
			struct membership *msptr = mptr->data;

			if (msptr->client_p->from == server_p && !IsDeaf(msptr->client_p))
			{
				reached = true;
				break;
			}
		}

		if (!reached)
			sendto_one_tags(server_p, CAP_STAG, NOCAPS,
				data->msgbuf != NULL ? data->msgbuf->n_tags : 0,
				data->msgbuf != NULL ? data->msgbuf->tags : NULL,
				":%s %s %s :%s", use_id(source_p), command, data->chptr->chname, data->text);
	}
}

/* called only for messages that went to the whole channel */
static void
hook_store(void *data_)
{
	hook_data_privmsg_channel *data = data_;
	struct Client *source_p = data->source_p;
	struct Channel *chptr = data->chptr;
	struct history *h;
	struct line *l;
	const char *tag;
	char source[USERHOST_REPLYLEN];
	rb_dlink_node *ptr;

	if (data->msgtype != MESSAGE_TYPE_PRIVMSG && data->msgtype != MESSAGE_TYPE_NOTICE)
		return;
	if (!history_allowed(chptr) || !IsPerson(source_p) || EmptyString(data->text))
		return;
	/* of the CTCPs only /me is conversation */
	if (data->text[0] == '\001' && strncmp(data->text, "\001ACTION ", 8) != 0)
		return;

	relay_to_other_links(data, data->msgtype == MESSAGE_TYPE_PRIVMSG ? "PRIVMSG" : "NOTICE");

	h = get_history(chptr);
	if (h == NULL)
	{
		if (rb_dictionary_size(histories) >= HISTORY_CHANNELS)
			return;

		h = rb_malloc(sizeof(*h));
		rb_strlcpy(h->name, chptr->chname, sizeof(h->name));
		h->chptr = chptr;
		rb_dictionary_add(histories, h->name, h);
	}

	l = rb_malloc(sizeof(*l));
	l->received = rb_current_time();
	l->command = data->msgtype == MESSAGE_TYPE_PRIVMSG ? "PRIVMSG" : "NOTICE";
	l->text = rb_strdup(data->text);
	snprintf(source, sizeof(source), "%s!%s@%s", source_p->name, source_p->username, source_p->host);
	l->source = rb_strdup(source);
	if (source_p->user != NULL && !EmptyString(source_p->user->suser))
		l->account = rb_strdup(source_p->user->suser);

	tag = data->msgbuf != NULL ? msgbuf_get_tag(data->msgbuf, "msgid") : NULL;
	if (tag != NULL)
		l->msgid = rb_strdup(tag);

	tag = data->msgbuf != NULL ? msgbuf_get_tag(data->msgbuf, "time") : NULL;
	if (tag != NULL && valid_stamp(tag))
		rb_strlcpy(l->stamp, tag, sizeof(l->stamp));
	else
		format_stamp(l->stamp, sizeof(l->stamp));

	/* keep time order: lines from other servers may arrive slightly late */
	for (ptr = h->lines.tail; ptr != NULL; ptr = ptr->prev)
	{
		struct line *prev = ptr->data;

		if (strcmp(prev->stamp, l->stamp) <= 0)
			break;
	}

	if (ptr == NULL)
		rb_dlinkAdd(l, &l->node, &h->lines);
	else if (ptr->next == NULL)
		rb_dlinkAddTail(l, &l->node, &h->lines);
	else
		rb_dlinkAddBefore(ptr->next, l, &l->node, &h->lines);

	while (rb_dlink_list_length(&h->lines) > HISTORY_LINES)
		free_line(h, h->lines.head->data);
}

static int
collect(const struct history *h, struct line **lines)
{
	rb_dlink_node *ptr;
	int n = 0;

	if (h == NULL)
		return 0;

	RB_DLINK_FOREACH(ptr, h->lines.head)
	{
		if (n == HISTORY_LINES)
			break;
		lines[n++] = ptr->data;
	}
	return n;
}

static const char *
start_batch(struct Client *client_p, const char *type, const char *param, bool end)
{
	static char id[BATCH_ID_LEN];
	struct MsgTag tag = { "draft/chathistory-end", NULL, CLICAP_BATCH };

	if (!IsClientCapable(client_p, CLICAP_BATCH))
		return NULL;

	generate_batch_id(id, sizeof(id));
	sendto_one_tags(client_p, NOCAPS, NOCAPS, end ? 1 : 0, &tag, ":%s BATCH +%s %s%s%s",
		me.name, id, type, param != NULL ? " " : "", param != NULL ? param : "");
	return id;
}

static void
end_batch(struct Client *client_p, const char *id)
{
	if (id != NULL)
		sendto_one(client_p, ":%s BATCH -%s", me.name, id);
}

static void
send_lines(struct Client *client_p, const char *chname, struct line **lines, int count, bool end)
{
	uint64_t cap_time = capability_get(cli_capindex, "server-time", NULL);
	uint64_t cap_account = capability_get(cli_capindex, "account-tag", NULL);
	const char *id = start_batch(client_p, "chathistory", chname, end);

	for (int i = 0; i < count; i++)
	{
		struct line *l = lines[i];
		struct MsgTag tags[4];
		size_t n = 0;

		if (id != NULL)
			tags[n++] = (struct MsgTag){ "batch", id, CLICAP_BATCH };
		if (cap_time != 0)
			tags[n++] = (struct MsgTag){ "time", l->stamp, cap_time };
		if (l->msgid != NULL)
			tags[n++] = (struct MsgTag){ "msgid", l->msgid, CLICAP_MESSAGE_TAGS };
		if (l->account != NULL && cap_account != 0)
			tags[n++] = (struct MsgTag){ "account", l->account, cap_account };

		sendto_one_tags(client_p, NOCAPS, NOCAPS, n, tags, ":%s %s %s :%s",
			l->source, l->command, chname, l->text);
	}

	end_batch(client_p, id);
}

static void
hook_join(void *data_)
{
	hook_data_channel_activity *data = data_;
	struct Client *client_p = data->client;
	struct Channel *chptr = data->chptr;
	struct line *lines[HISTORY_LINES];
	uint64_t cap_time;
	int n, count;

	if (!MyClient(client_p) || !history_allowed(chptr))
		return;

	sendto_one(client_p, ":%s NOTICE %s :*** %s keeps its recent messages (+H): people who join can read them.",
		me.name, client_p->name, chptr->chname);

	/* these ask for what they want with CHATHISTORY */
	if (IsClientCapable(client_p, CLICAP_CHATHISTORY))
		return;

	/* without server-time old lines would look like new ones */
	cap_time = capability_get(cli_capindex, "server-time", NULL);
	if (cap_time == 0 || !IsClientCapable(client_p, cap_time))
		return;

	n = collect(get_history(chptr), lines);
	if (n == 0)
		return;

	count = n < HISTORY_JOIN_LINES ? n : HISTORY_JOIN_LINES;
	send_lines(client_p, chptr->chname, lines + n - count, count, count == n);
}

static void
hook_destroy(void *data_)
{
	hook_data_channel *data = data_;
	struct history *h = rb_dictionary_retrieve(histories, data->chptr->chname);

	if (h != NULL)
		drop_history(h);
}

static void
fail(struct Client *source_p, const char *code, const char *context, const char *description)
{
	sendto_one(source_p, ":%s FAIL CHATHISTORY %s %s :%s", me.name, code, context, description);
}

/* "timestamp=..." or "msgid=..." to a position; false if it cannot be parsed */
static bool
parse_selector(const char *arg, struct line **lines, int n, struct selector *sel)
{
	if (strncmp(arg, "timestamp=", 10) == 0)
	{
		const char *stamp = arg + 10;
		int i;

		if (!valid_stamp(stamp))
			return false;

		for (i = 0; i < n && strcmp(lines[i]->stamp, stamp) < 0; i++)
			;
		sel->before = i;
		for (; i < n && strcmp(lines[i]->stamp, stamp) == 0; i++)
			;
		sel->after = i;
		return true;
	}

	if (strncmp(arg, "msgid=", 6) == 0 && arg[6] != '\0')
	{
		for (int i = 0; i < n; i++)
		{
			if (lines[i]->msgid != NULL && strcmp(lines[i]->msgid, arg + 6) == 0)
			{
				sel->before = i;
				sel->after = i + 1;
				return true;
			}
		}
		/* unknown or expired: select nothing in any direction */
		sel->before = -1;
		sel->after = -1;
		return true;
	}

	return false;
}

static int
parse_limit(const char *arg)
{
	int limit = 0;

	if (*arg == '\0')
		return 0;

	for (; *arg != '\0'; arg++)
	{
		if (!IsDigit(*arg))
			return 0;
		if (limit <= HISTORY_LINES)
			limit = limit * 10 + (*arg - '0');
	}

	return limit > HISTORY_LINES ? HISTORY_LINES : limit;
}

struct target
{
	const char *name;
	const char *stamp;
};

static int
cmp_target(const void *a, const void *b)
{
	return strcmp(((const struct target *)a)->stamp, ((const struct target *)b)->stamp);
}

/* CHATHISTORY TARGETS <timestamp> <timestamp> <limit> */
static void
chathistory_targets(struct Client *source_p, int parc, const char *parv[])
{
	struct target *found;
	rb_dlink_node *ptr;
	const char *low, *high, *id;
	int limit, n = 0, first = 0, count;
	bool backwards;

	if (parc != 5)
	{
		fail(source_p, "INVALID_PARAMS", "TARGETS", parc < 5 ? "Insufficient parameters" : "Too many parameters");
		return;
	}

	if (strncmp(parv[2], "timestamp=", 10) != 0 || !valid_stamp(parv[2] + 10) ||
	    strncmp(parv[3], "timestamp=", 10) != 0 || !valid_stamp(parv[3] + 10))
	{
		fail(source_p, "INVALID_PARAMS", "TARGETS", "Invalid timestamp");
		return;
	}

	limit = parse_limit(parv[4]);
	if (limit == 0)
	{
		fail(source_p, "INVALID_PARAMS", "TARGETS", "Invalid limit");
		return;
	}

	low = parv[2] + 10;
	high = parv[3] + 10;
	backwards = strcmp(low, high) > 0;
	if (backwards)
	{
		const char *swap = low;
		low = high;
		high = swap;
	}

	found = rb_malloc(sizeof(*found) * (rb_dlink_list_length(&source_p->user->channel) + 1));

	RB_DLINK_FOREACH(ptr, source_p->user->channel.head)
	{
		struct membership *msptr = ptr->data;
		struct history *h = get_history(msptr->chptr);
		struct line *last;

		if (h == NULL || h->lines.tail == NULL)
			continue;

		last = h->lines.tail->data;
		if (strcmp(last->stamp, low) <= 0 || strcmp(last->stamp, high) >= 0)
			continue;

		found[n].name = msptr->chptr->chname;
		found[n].stamp = last->stamp;
		n++;
	}

	qsort(found, n, sizeof(*found), cmp_target);

	count = n < limit ? n : limit;
	if (backwards)
		first = n - count;

	id = start_batch(source_p, "draft/chathistory-targets", NULL, count == n);
	for (int i = first; i < first + count; i++)
	{
		struct MsgTag tag = { "batch", id, CLICAP_BATCH };

		sendto_one_tags(source_p, NOCAPS, NOCAPS, id != NULL ? 1 : 0, &tag,
			":%s CHATHISTORY TARGETS %s %s", me.name, found[i].name, found[i].stamp);
	}
	end_batch(source_p, id);

	rb_free(found);
}

static void
m_chathistory(struct MsgBuf *msgbuf_p, struct Client *client_p, struct Client *source_p, int parc, const char *parv[])
{
	struct line *lines[HISTORY_LINES];
	struct selector a = { 0, 0 }, b = { 0, 0 };
	struct Channel *chptr = NULL;
	const char *sub, *target;
	char context[64];
	int expected, limit, n, start = 0, stop = 0;
	bool between, end = false;

	if (!IsOper(source_p))
		source_p->localClient->sent_parsed += 2;

	if (parc < 2)
	{
		fail(source_p, "INVALID_PARAMS", "*", "Insufficient parameters");
		return;
	}

	sub = parv[1];
	if (rb_strcasecmp(sub, "TARGETS") == 0)
	{
		chathistory_targets(source_p, parc, parv);
		return;
	}

	between = rb_strcasecmp(sub, "BETWEEN") == 0;
	if (!between && rb_strcasecmp(sub, "LATEST") != 0 && rb_strcasecmp(sub, "BEFORE") != 0 &&
	    rb_strcasecmp(sub, "AFTER") != 0 && rb_strcasecmp(sub, "AROUND") != 0)
	{
		snprintf(context, sizeof(context), "%.32s", sub);
		fail(source_p, "INVALID_PARAMS", context, "Unknown command");
		return;
	}

	snprintf(context, sizeof(context), "%.32s", sub);
	expected = between ? 6 : 5;
	if (parc != expected)
	{
		fail(source_p, "INVALID_PARAMS", context, parc < expected ? "Insufficient parameters" : "Too many parameters");
		return;
	}

	target = parv[2];
	limit = parse_limit(parv[expected - 1]);
	if (limit == 0)
	{
		fail(source_p, "INVALID_PARAMS", context, "Invalid limit");
		return;
	}

	if (IsChannelName(target))
	{
		chptr = find_channel(target);
		if (chptr == NULL || find_channel_membership(chptr, source_p) == NULL)
		{
			sendto_one(source_p, ":%s FAIL CHATHISTORY INVALID_TARGET %s %.64s :Messages could not be retrieved",
				me.name, context, target);
			return;
		}
		target = chptr->chname;
	}

	/* private messages are not kept, a nickname gets an empty batch */
	n = chptr != NULL ? collect(get_history(chptr), lines) : 0;

	if (!(rb_strcasecmp(sub, "LATEST") == 0 && strcmp(parv[3], "*") == 0) &&
	    !parse_selector(parv[3], lines, n, &a))
	{
		fail(source_p, "INVALID_PARAMS", context, "Invalid message reference");
		return;
	}

	if (between && !parse_selector(parv[4], lines, n, &b))
	{
		fail(source_p, "INVALID_PARAMS", context, "Invalid message reference");
		return;
	}

	if (a.before < 0 || b.before < 0)
	{
		/* a msgid we do not have */
	}
	else if (rb_strcasecmp(sub, "LATEST") == 0)
	{
		stop = n;
		start = stop - a.after > limit ? stop - limit : a.after;
		end = start == a.after;
	}
	else if (rb_strcasecmp(sub, "BEFORE") == 0)
	{
		stop = a.before;
		start = stop > limit ? stop - limit : 0;
		end = start == 0;
	}
	else if (rb_strcasecmp(sub, "AFTER") == 0)
	{
		start = a.after;
		stop = n - start > limit ? start + limit : n;
		end = stop == n;
	}
	else if (rb_strcasecmp(sub, "AROUND") == 0)
	{
		start = a.before > limit / 2 ? a.before - limit / 2 : 0;
		stop = n - start > limit ? start + limit : n;
	}
	else if (a.before <= b.before)
	{
		/* between, forwards in time */
		start = a.after;
		stop = b.before > start ? b.before : start;
		end = stop - start <= limit;
		if (!end)
			stop = start + limit;
	}
	else
	{
		/* between, backwards in time */
		start = b.after;
		stop = a.before > start ? a.before : start;
		end = stop - start <= limit;
		if (!end)
			start = stop - limit;
	}

	send_lines(source_p, target, lines + start, stop - start, end);
}

static int
_modinit(void)
{
	static char limit[8];

	mode_history = cflag_add('H', chm_simple);
	if (mode_history == 0)
		return -1;

	histories = rb_dictionary_create("channel history", (DCF)irccmp);
	expire_ev = rb_event_addish("cn_history_expire", expire_histories, NULL, 60);

	snprintf(limit, sizeof(limit), "%d", HISTORY_LINES);
	add_isupport("CHATHISTORY", isupport_string, limit);
	add_isupport("MSGREFTYPES", isupport_string, "timestamp,msgid");

	return 0;
}

static void
destroy_cb(rb_dictionary_element *delem, void *unused)
{
	free_history(delem->data);
}

static void
_moddeinit(void)
{
	delete_isupport("CHATHISTORY");
	delete_isupport("MSGREFTYPES");
	rb_event_delete(expire_ev);
	rb_dictionary_destroy(histories, destroy_cb, NULL);
	cflag_orphan('H');
}

DECLARE_MODULE_AV2(cn_history, _modinit, _moddeinit, cn_history_clist, NULL, cn_history_hfnlist, cn_history_cap_list, NULL, cn_history_desc);
