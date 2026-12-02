# cnircd -- ChatNet's Solanum fork

This is [Solanum](https://github.com/solanum-ircd/solanum), forked at
commit `48db98ab2b4191ba75047a74c79a353e4f82bf5a`, with the patches
[ChatNet](https://chatnet.gg/) runs in production applied on top. If
you're linking a leaf into ChatNet, build this instead of vanilla
Solanum -- it saves you from re-discovering the same build/runtime
issues we already hit.

Linking is by application: staff review every request
([chatnet.gg/routing](https://chatnet.gg/routing.html)) and give you
your SID and link password once it's approved. This repo is just the
ircd and a leaf config template (`etc/ircd.conf.sample`) -- having the
code doesn't link you to anything, the hub has to accept you first.

## Patches on top of upstream, in commit order

1. **Drop `arc4random_stir()` calls** -- glibc >= 2.36 dropped this
   legacy BSD reseed call; `librb`'s no-TLS PRNG backend still called
   it, which is an undefined-reference link failure on current
   distros (Debian bookworm and newer). Safe to drop: glibc's
   `arc4random()` already self-reseeds.
2. **`authd`: pin nameserver validation to `PF_INET`** -- upstream's
   `PF_UNSPEC` probe returns `EAFNOSUPPORT` in some container
   runtimes, which kills DNS resolution (and then the whole ircd, via
   a separate respawn-path bug) even though real nameservers are
   configured. ChatNet only uses IPv4 nameservers, so this sidesteps
   the unsupported probe rather than fixing it generally -- if you
   need real dual-stack nameserver validation, don't cherry-pick this
   one.
3. **Hide channel mode `+P` from `MODE` queries** -- ChatNet-specific.
   `+P` marks a channel as permanent (survives its last member
   parting) for services-side use; this keeps that mechanism intact
   but stops it from showing up in a regular `/mode #chan` unless the
   querying client holds the `auspex:cmodes` oper privilege. Skip or
   revert this one if your network doesn't want that behavior --
   grant `auspex:cmodes` to every oper privset to get full visibility
   back with zero source changes.
4. **Hide service bots from `/STATS p`** -- ChatNet-specific. Stock
   `stats_operedup()` (`modules/m_stats.c`) lists every currently-opered
   client network-wide, which includes pseudoclient bots (e.g. cncheck,
   vhost `chatnet/bot/*`) alongside real staff. Skips any opered client
   whose displayed host matches `chatnet/bot*` before it's counted or
   printed, so `/STATS p` shows real staff, not bots. Harmless to keep
   even if your network has no bots under that vhost pattern -- it's
   simply never a match.

5. **Services-set hosts may carry any nick character** -- ChatNet-specific.
   `clean_host()` in `m_chghost.c`, `m_signon.c` and `m_nick.c` only
   accepted hostname characters, so a services cloak like
   `user/Gabiy[a]n` got mangled. They now accept hostname *or* nick
   characters (`IsCloakHostChar()`); client-supplied hostnames are still
   checked with `IsHostChar()`. If you take only some of these three
   files, take `m_nick.c` too, or the hub will KILL such users on every
   relink burst.

## Also in this tree

- **`CHANTS`** (`modules/m_chants.c`) -- admin-only command that sets a
  channel's TS6 timestamp directly and relays it to every linked
  server. TS6 only ever lets a channel's TS go down; this is the escape
  hatch for when something has lowered it by mistake.
- **Build fixes** -- a FreeBSD build fix (portable test-runtime
  extraction, ltdl lookup under `/usr/local`), and `datecode.h` is now a
  declared dependency of `librb` and `libircd`, so a parallel build on a
  fresh tree no longer fails with `datecode.h: No such file or
  directory`.

## The sample config

`etc/ircd.conf.sample` is the leaf template (copy `etc/exempt-cw.conf.sample` to `exempt-cw.conf` next to it
first: the template `.include`s that file). Fill in the `<<-- ... -->>`
placeholders (server name, SID, link password, hub address, the routing
O-line hashes you're given) and it loads as is. It already carries the
things that have to match the rest of the network:

- **All eight privsets** -- `admin`, `global`, `local`, `abuse-bot`,
  `cerberus`, `cncheck`, `realhostbot`, `bopm`. A server propagates an
  oper's privset *name*, so every server has to define all of them the
  same way; a missing one shows up as an oper with no privileges and
  "unknown privset" in the log.
- **Service aliases** -- the nick service is `DogTag`; `/NickServ` and
  `/NS` are aliases for it, and `identify_service` points at it.
- The `service{}` blocks for the network's services, the `+x` cloak
  and STS modules, and the same channel/general settings as the rest
  of the network.

## Extensions bundled in `extensions/`

Not part of upstream, loaded by the bundled config:

- `cap_sts.c` -- IRCv3 STS, advertises the real TLS port.
- `cn_ip_cloak.c` -- the `CN-` anonymous IP/host cloak (`+x`).
- `cn_whois_notify.c` -- notifies on WHOIS (`+W`), staff and bots excluded.
- `cn_uplink.c` -- preferred uplink, failover and failback.
- `cn_clone_except.c` -- per-host connection limit exceptions from services.
- `cn_chanrename.c` -- RENAME: change the capitalisation of a channel name.

`extb_account`, `sno_globaloper`, `sno_farconnect`, `invite_notify` and `chm_operonly`
are stock Solanum extensions that every ChatNet server loads. `sno_farconnect` adds the
snomask `+F` (`/MODE <nick> +s +F`): an oper sees the clients that connect to and exit from
the other servers, not only their own (connects that are part of a netjoin/netsplit are
not shown, to avoid a flood).

Each patch is its own commit with a full explanation in the commit
message -- `git log` for the details, this file is just the index.

## Building

Step by step for a new ChatNet server: see `docs/LEAF-SETUP.md`. If you're containerizing
it, watch Docker's default `nofile` ulimit: it's often high enough
that Solanum's fd-indexed table sizing tries to allocate a huge amount
of memory and segfaults at startup. Cap it explicitly (ChatNet uses
`65536`).

## Staying in sync with upstream

Run `./sync-upstream.sh` to rebase these patches onto the latest
upstream Solanum -- it stops for you to resolve by hand if a patch no
longer applies cleanly. A GitHub Action can also run this on a
schedule and open a PR automatically; see the repo settings if one
isn't already configured.

Note that a patch can become obsolete rather than conflict -- e.g. the
original "real build date" patch here was dropped entirely once
upstream shipped its own proper fix for the same `__DATE__` placeholder
issue (see commit history around 2026-08-20's sync). Always check
*why* a patch no longer applies, not just whether it does.

## ChatNet Development

- **sh** (abcx@chatnet.gg) -- maintainer

Thanks to the ChatNet staff for testing these patches on real linked
leaves before they landed here:

- **w0od** (w0od@chatnet.gg)
- **TGS** (tgs@chatnet.gg)
- **Astro** (astro@chatnet.gg)
- **bitmaster** (bitmaster@chatnet.gg)

## One configuration standard for every server

`etc/chatnet-common.conf`, `etc/chatnet-clients.conf` and `etc/chatnet-webirc.conf` hold what must be identical on
every ChatNet server: the module list per role and the privilege sets. Put them next to `ircd.conf`, `.include` them
once before the `auth{}` and `operator{}` blocks, and keep only what is local to the server (name, SID, ports,
certificates, `connect{}`, `operator{}`, classes, `auth{}`) in its own `ircd.conf`.

`tools/chatnet-audit.py <ircd.conf> <hub|leaf|leaf-webirc>` compares a server's configuration with the standard and
prints only the differences (missing modules, privilege sets that differ, peers without an `exempt{}`, the
`exempt-cw.conf` include). It is read-only.
