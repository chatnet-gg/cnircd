/*
 * cn_relayhost.c: per-person hosts for relay (bridge) connections
 *
 * A relay service such as Staffetta connects one client per remote person,
 * all from the same address. Without help every one of them shows the same
 * cloaked host. For connections that land in the connection class "relay" this
 * module replaces the host with "<ident>.relay.chatnet.gg", where <ident> is
 * the username the relay chose for that person. The result is one stable,
 * distinct host per person, so a ban on *!*ident@* still hits exactly that
 * person and the shared address is no longer visible to ordinary users.
 *
 * The real address stays in orighost and sockhost, so operators still see it
 * in WHOIS. Only an auth{} block that names the class "relay" (and is itself
 * limited by IP and password) can reach this; ordinary users are untouched.
 *
 * Load after cn_ip_cloak so this host is the last one set.
 */

#include "stdinc.h"
#include "modules.h"
#include "hook.h"
#include "client.h"
#include "class.h"
#include "ircd.h"
#include "s_conf.h"
#include "s_user.h"

#define RELAY_CLASS  "relay"
#define RELAY_SUFFIX "relay.chatnet.gg"

static const char cn_relayhost_desc[] =
	"Gives relay connections a per-person host built from the username";

static void relay_new_user(void *data);

mapi_hfn_list_av1 cn_relayhost_hfnlist[] = {
	{ "new_local_user", relay_new_user },
	{ NULL, NULL }
};

DECLARE_MODULE_AV2(cn_relayhost, NULL, NULL, NULL, NULL,
			cn_relayhost_hfnlist, NULL, NULL, cn_relayhost_desc);

static void
relay_new_user(void *vdata)
{
	struct Client *source_p = vdata;
	const char *cls, *ident;
	char host[HOSTLEN + 1];
	size_t i, n = 0;
	char label[USERLEN + 1];

	if (!MyConnect(source_p))
		return;

	cls = get_client_class(source_p);
	if (cls == NULL || irccmp(cls, RELAY_CLASS) != 0)
		return;

	ident = source_p->username;
	if (*ident == '~')
		ident++;

	/* keep only characters that are valid in a host label */
	for (i = 0; ident[i] != '\0' && n < sizeof(label) - 1; i++)
	{
		char c = ident[i];
		if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		    (c >= '0' && c <= '9') || c == '-')
			label[n++] = c;
	}
	label[n] = '\0';
	if (n == 0)
		return;

	snprintf(host, sizeof(host), "%s.%s", label, RELAY_SUFFIX);
	rb_strlcpy(source_p->host, host, sizeof(source_p->host));

	/* hide the cloak module's +x toggle: this host is not the cloak */
	SetDynSpoof(source_p);
	source_p->umodes &= ~user_modes['x'];
}
