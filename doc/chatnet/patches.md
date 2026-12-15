# What cnircd changes in Solanum

cnircd is the ircd of [ChatNet](https://chatnet.gg/), built on [Solanum](https://github.com/solanum-ircd/solanum)
(forked at commit `48db98ab2b4191ba75047a74c79a353e4f82bf5a`) and, through it, ircd-ratbox. This page is the index
of what differs from Solanum. Each change is its own commit with a full explanation: `git log` has the details.

## Changes to Solanum's own code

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

## Extensions that are ours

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
