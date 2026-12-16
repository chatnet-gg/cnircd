# Network upgrade with one command

The ircd never runs anything: the module `cn_update` writes a version number into a file, and a local agent downloads
the release, checks its signature, builds it, checks the config, switches, and goes back if the server does not come
back. Linux and FreeBSD (a real network upgrade has run on a FreeBSD 14.5 server, see [FreeBSD](#freebsd)).

## Once per server (as the ircd user, never root)

Needs: bash, python3 >= 3.8, ssh-keygen, the usual cnircd build tools, and libhyperscan with its headers for the
spam filter. `meson install` has already put everything in `<node>/update/` (the agent, its scripts, `allowed_signers`
with the public release keys, empty `spool/ releases/ src/ local-modules/`).

1. The module is loaded by the standard (`standard/common.conf` has `loadmodule "extensions/cn_update";`).
2. The people who may upgrade get `privset = "netadmin";` in their operator{} / saslop{} block (it is `admin` plus
   `oper:update`, defined in the standard, so it exists on every server).
3. Dry run, read it, then add `--apply`:

       ~/cnircd/update/install-node.sh --ircd-dir ~/cnircd --seq 1 --restart systemd:cnircd-leaf

   `--restart` is `systemd:UNIT` (needs a sudoers line for that one command, the installer prints it),
   `userunit:UNIT`, `cron`, or `pm2:NAME`. It writes `agent.conf` and the cron line of the agent; that is all.
4. Nothing else is needed: a server with `update/spool` finds its spool by itself and the coordinator is the one
   the program was built for (`-Dupdate_coordinator`, default `Hub.EU.ChatNet.Gg`). Only the coordinator itself
   has an `update.conf`, next to its `ircd.conf`, with the list of servers (`expect`, `first`, `skip`).

The first release with this module (1.5.0) is installed by hand; the command upgrades to the releases after it.

## Where things are

One folder holds everything the update needs, inside the server's own:

    ~/cnircd/
      bin/ etc/ modules/ help/ logs/ var/    the server; bin/ is a link into the release it runs (after the first upgrade)
      update/                                everything the update needs; nothing in it is edited by hand
        cn-update-agent, node-*.sh, allowed_signers, agent.conf   the agent and its scripts
        spool/                the agent's state
        releases/<commit>/    each built version (bin/, modules/, help/, standard/); `bin` points into one of them
        src/<commit>/         the source it was built from
        local-modules/        your own modules, rebuilt with every release (next section)

The standard configuration is inside every release (`releases/<commit>/standard/`), so switching to a new version
switches the standard too; the server's own `etc/ircd.conf` is never rewritten.

A server installed the old way keeps working and keeps upgrading, whatever it is called: the agent reads `REL_DIR`,
`SRC_DIR` and `LOCAL_MODULES_DIR` from `agent.conf` (without them the old names `<ircd_dir>-rel/`, `~/cnircd-build/` and
`~/cn-update/local-modules` apply), and a conf that still `.include`s its own copies of `chatnet-*.conf` is handled by
copying the new ones. `migrate-layout.sh` gathers such a server's built versions and sources next to its agent (`releases/`
and `src/` instead of `<ircd_dir>-rel/` and `~/cnircd-build/`), leaving links at the old names, without restarting it.

## Local modules (a game bot, a private extension)

A module that is not in cnircd must be rebuilt against every new release, or the new build lacks it and the upgrade
stops ("MISSING module"). Put it in `~/cnircd/update/local-modules/<name>/` with a `meson.build` of its own:

    shared_module('m_mymodule', 'm_mymodule.c',
      name_prefix: '', name_suffix: 'so',
      dependencies: [libircd_dep, librb_dep, global_include_dep],
      install: true, install_dir: moduledir / 'extensions')

`node-build.sh` copies every folder there into the source tree (`extensions/local/`) before the usual `meson setup`
and `ninja`, so it is compiled and installed into the release together with cnircd. If it does not compile the
build stops and nothing live is touched. Other libraries are added the normal meson way
(`curl_dep = dependency('libcurl')`).

## On upgrade day

    /UPDATE ON *            every server, for 24 hours (from any server, like a remote REHASH)
    /UPDATE START 1.5.1     from any server: the coordinator is asked and answers you (the server must be listed in update.conf)
    /UPDATE STATUS [server] progress, and why a run failed; with a server mask (/UPDATE STATUS *) every matching server answers
    /UPDATE ABORT           no more servers are touched
    /UPDATE OFF *

Nothing restarts until every server has built the release. Then one server at a time: farthest first, coordinator
last. Any failure stops the run. Users get a network-wide notice before the first restart and at the end.

## Making a release (release manager)

    ./make-release.sh <cnircd git dir> <tag> <version> <seq> <private key> <web dir>

`seq` must grow at every release.

A fix to an already released version does not need a new version number: publish it as a revision, `1.5.0-2`
(`<version>` is `x.y.z` or `x.y.z-N`, N from 1 to 999), with a higher `seq`, and run `/UPDATE 1.5.0-2`. The version
people see (tag, `/VERSION`, the site) stays 1.5.0; `seq` is what keeps the nodes from going backwards.

The tarball also carries `etc/chatnet-{common,clients,webirc,swhois}.conf`, copies of `standard/{common,clients,webirc,swhois}.conf`
that are not in the repository. The `node-build.sh` and `node-upgrade.sh` that were installed on the servers with 1.5.0
look for the standard there; without the copies they stop at the build. Once every server has the scripts of this
version (`install-node.sh` copies them), the block in `make-release.sh` can go.

## FreeBSD

Everything above applies. What is different, and what has been tried on a real FreeBSD 14.5 server:

- `bash` and `python3` come from packages. `sha256sum` is in `/sbin`, which is not on cron's default `PATH`:
  `install-node.sh` writes the `PATH` of the shell that runs it into the cron line, so run it with `/sbin` in the `PATH`.
- There is no `/proc` and no `setsid`: the scripts ask `procstat -b` which binary a process runs, and start the server
  with `nohup` alone.
- Tried: build of a release (with a local module), `node-upgrade.sh --dry-run` on the real `ircd.conf`, and an upgrade of
  the whole network that included the FreeBSD server, restarted by a script that stops the server by its pid file and
  starts it again.
- Not tried on FreeBSD: `--restart pm2:NAME` through the agent, and the automatic way back (`node-downgrade.sh`) after a
  server that does not come up.

## What it protects against, and what it does not

- Only signed, newer releases are installed. Nothing typed on IRC becomes a command, a path or a URL.
- Whoever holds the signing key can run code on every server.
- The agent runs as the same user as the ircd: someone who already controls that user can change it.
