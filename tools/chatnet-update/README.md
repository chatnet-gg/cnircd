# Network upgrade with one command

The ircd never runs anything: the module `cn_update` writes a version number into a file, and a local agent downloads
the release, checks its signature, builds it, checks the config, switches, and goes back if the server does not come
back. Linux and FreeBSD. **FreeBSD support is not yet tested on a real FreeBSD host.**

## Once per server (as the ircd user, never root)

Needs: bash, python3 >= 3.8, ssh-keygen, the usual cnircd build tools, and libhyperscan with its headers for the
spam filter. `allowed_signers` in this directory holds the public release keys.

The first release with this module (1.5.0) is installed by hand; the command upgrades to the releases after it.

1. Load the module (`loadmodule "extensions/cn_update";`, already in `chatnet-common.conf`).
2. The people who may upgrade get `privset = "netadmin";` in their operator{} / saslop{} block (it is `admin` plus
   `oper:update`, defined in `chatnet-common.conf`, so it exists on every server).
3. Dry run, read it, then add `--apply`:

       ./install-node.sh --ircd-dir ~/ircd --coordinator hub.example.net --signers allowed_signers --seq 1 \
                         --restart systemd:cnircd-leaf

   `--restart` is `systemd:UNIT` (needs a sudoers line for that one command, the installer prints it),
   `userunit:UNIT`, `cron`, or `pm2:NAME`.
4. `REHASH` is enough to read `update.conf`.

## On upgrade day

    /UPDATE ON *            every server, for 24 hours (from any server, like a remote REHASH)
    /UPDATE START 1.5.1     on the coordinator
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

## What it protects against, and what it does not

- Only signed, newer releases are installed. Nothing typed on IRC becomes a command, a path or a URL.
- Whoever holds the signing key can run code on every server.
- The agent runs as the same user as the ircd: someone who already controls that user can change it.
