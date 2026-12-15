# cnircd

cnircd is the IRC server of [ChatNet](https://chatnet.gg/). It is built on [Solanum](https://github.com/solanum-ircd/solanum)
(the ircd of Libera Chat) and, through it, on ircd-ratbox and charybdis, and it keeps their licence (GPL v2) and credits.
It is made for ChatNet: the network's standard configuration, its extra modules and its network-wide upgrade
are part of the program. What differs from Solanum is listed in [doc/chatnet/patches.md](doc/chatnet/patches.md).

Linking a server into ChatNet is by application: the staff review every request at
[chatnet.gg/routing](https://chatnet.gg/routing.html) and give you your server name, SID and link password when it is
approved. Having the code does not link you to anything; the network has to accept you first.

## Install a server

You need a C compiler, `meson`, `ninja`, `pkg-config`, `flex`, `bison` and the development packages of OpenSSL, SQLite,
libltdl and Hyperscan (the ChatNet spam filter uses it):

```bash
sudo apt install build-essential meson ninja-build pkg-config flex bison \
     libssl-dev libsqlite3-dev libltdl-dev libhyperscan-dev      # or the equivalent for your distribution
```

Then, as the user that will run the server:

```bash
git clone https://github.com/chatnet-gg/cnircd && cd cnircd
meson setup build --prefix=$HOME/cnircd
ninja -C build
ninja -C build install
```

That is the whole installation. It leaves one folder, `~/cnircd`, with everything in it:

```
~/cnircd/
  bin/        the server and its tools (solanum, cnircd-audit, solanum-mkpasswd ...)
  modules/    the modules, ChatNet's included
  help/       the /HELP files
  etc/        your configuration: ircd.conf.example, reference.conf (and your ircd.conf)
  standard/   the ChatNet standard configuration: part of the program, replaced by every version, never edited
  logs/       the logs
  var/        the server's data
  update/     the network upgrade: its agent, the built versions, their sources, local modules (nothing to edit)
```

## Configure it

```bash
cd ~/cnircd/etc
cp ircd.conf.example ircd.conf
$EDITOR ircd.conf         # fill in the <<-- ... -->> placeholders: your server name, SID, the link password, the hub address
```

`ircd.conf` holds only what belongs to *your* server; it is about a hundred lines, mostly comments. Everything every ChatNet
server shares (modules, privilege sets, service aliases, classes, channel and general settings, DNS blacklists) is part of
the program and comes in with the one `.include "standard/leaf.conf"` line at the top: you do not copy it, you do not edit
it, and a new version brings the new one by itself. Use `standard/hub.conf` for a hidden hub and `standard/leaf-webirc.conf`
for a server with a web gateway. [doc/reference.conf](doc/reference.conf) explains every block.

The server needs a TLS certificate and DH parameters at `etc/ssl.pem` and `etc/dh.pem`
([how to make them](doc/chatnet/leaf-setup.md#2-a-certificate)). Then check the configuration and start, from the
folder of the server (the paths in `ircd.conf` are relative to it):

```bash
cd ~/cnircd
bin/solanum -conftest -configfile etc/ircd.conf
bin/solanum -configfile etc/ircd.conf
```

`bin/cnircd-audit etc/ircd.conf leaf` compares your configuration with the standard and prints only the differences.

More: [doc/chatnet/leaf-setup.md](doc/chatnet/leaf-setup.md) (step by step, from a bare machine to a linked server).

## Upgrades

ChatNet upgrades with one command from IRC (`UPDATE`, for the operators allowed to), without anybody logging in to the servers.
Nothing is run because of what arrives over IRC: the server only writes a version number, and a small separate agent
downloads the signed release, builds it on the machine, checks the configuration with the new binary, switches to it and
goes back to the old one if it does not come up. Set the agent up once with `~/cnircd/update/install-node.sh`
([how it works](tools/chatnet-update/README.md)). Modules of your own (for example a game bot's module) go in
`~/cnircd/update/local-modules/<name>/` with a `meson.build`, and are built with every release.

## Platform notes

 * **FreeBSD**: if you compile with IPv6 you may have problems with IPv4 because of how the socket code is written;
   `sysctl net.inet6.ip6.v6only=0` fixes it.
 * **Solaris**: put `/usr/gnu/bin` and `/usr/gnu/sbin` before `/usr/bin` and `/usr/sbin` in `PATH`. A 32-bit binary
   must be started as `ulimit -n 4095 ; LD_PRELOAD_32=/usr/lib/extendedFILE.so.1 ./solanum`.
 * **Containers**: Docker's default `nofile` limit is often so high that the server sizes its tables from it, tries to
   allocate a huge amount of memory and segfaults at start. Cap it (ChatNet uses `65536`).
 * The files `/etc/services`, `/etc/protocols` and `/etc/resolv.conf` should be readable by the user running the server.

TLS: one of OpenSSL 1.1.0 or newer or LibreSSL (`-Dopenssl=enabled`), mbedTLS (`-Dmbedtls=enabled`), GnuTLS
(`-Dgnutls=enabled`); if several are installed the build prefers mbedTLS, then OpenSSL, then GnuTLS. `meson configure build`
lists every build option. Use the default values for nick and topic length: they are part of the network standard.

## Tests

```bash
meson test -C build
```

## Documentation

 * [doc/chatnet/leaf-setup.md](doc/chatnet/leaf-setup.md): setting up a server
 * [doc/reference.conf](doc/reference.conf), [doc/ircd.conf.example](doc/ircd.conf.example): the configuration
 * [doc/chatnet/patches.md](doc/chatnet/patches.md): what cnircd changes in Solanum
 * [doc/chatnet/upstream-sync.md](doc/chatnet/upstream-sync.md): how the changes follow Solanum
 * [tools/chatnet-update/README.md](tools/chatnet-update/README.md): the network upgrade
 * [doc/readme.txt](doc/readme.txt): the rest of the documentation, inherited from Solanum
 * [CONTRIBUTING.md](CONTRIBUTING.md), [NEWS.md](NEWS.md)

## People

Maintained by **sh** (abcx@chatnet.gg). Thanks to the ChatNet staff who tested every change on real linked servers:
**w0od**, **TGS**, **Astro** and **bitmaster**; and to everyone who worked on Solanum, charybdis and ircd-ratbox
([CREDITS](CREDITS)).
