# Setting up a ChatNet server (leaf or hub)

From a bare machine to a linked server. What you install is identical to what the ChatNet servers run; you add only the
data ChatNet gives you. The short version is in the [README](../../README.md); this page has every step.

## 1. Build and install

You need a C compiler, meson, ninja, pkg-config, flex, bison and the development packages of OpenSSL, SQLite, libltdl and
Hyperscan (`libhyperscan-dev`; a server that only runs a binary built elsewhere needs just `libhyperscan5`).

    git clone https://github.com/chatnet-gg/cnircd && cd cnircd
    git checkout v1.5.0                      # or the release the ChatNet admin tells you
    meson setup build --prefix=$HOME/cnircd
    ninja -C build
    ninja -C build install

Run it as the user that will run the server, not as root. Use the default nick and topic lengths: they are part of the
network standard. `~/cnircd` is now the whole server (`bin/ etc/ help/ logs/ modules/ var/ update/`).

## 2. A certificate

The server wants a TLS certificate and DH parameters. A self-signed one is fine for a leaf; Let's Encrypt works too
(concatenate the private key and the full chain into `ssl.pem`):

    cd ~/cnircd/etc
    openssl req -x509 -newkey rsa:4096 -sha256 -nodes -days 3650 -subj "/CN=your-assigned-name.chatnet.gg" \
        -keyout ssl.pem -out ssl.crt && cat ssl.crt >> ssl.pem && rm ssl.crt
    openssl dhparam -out dh.pem 2048
    chmod 600 ssl.pem

## 3. The configuration

    cd ~/cnircd/etc
    cp ircd.conf.example ircd.conf

Open `ircd.conf` and fill in the `<<-- ... -->>` placeholders. It holds only what is local to your server. Everything
that is the same on every ChatNet server (modules, privilege sets, service aliases, classes, channel and general
settings, DNS blacklists) is the standard that comes with the program, in `etc/standard/`, pulled in by the single line at
the top of `ircd.conf`:

| the server is | the line |
|---|---|
| a leaf that serves users | `.include "standard/leaf.conf"` |
| a leaf with a web gateway | `.include "standard/leaf-webirc.conf"` |
| a hidden hub (no users) | `.include "standard/hub.conf"` |

Do not copy or edit the files in `etc/standard/`: every new version replaces them, so you can never be running an old
standard. If you need something different for your box, say it in `ircd.conf` (for example a `class "users"` block with your
own `max_number`: the later definition wins).

Files the server keeps next to `ircd.conf` by itself, which you do not create: `exempt-cw.conf` (connection limits
that ChatNet's services push), and, if you use them, `shun.db`, `jail.db`, `uplink.plan` (see
[uplink.plan.example](uplink.plan.example)).

## 4. What the ChatNet admin gives you

Your server name and SID, the link password and the address of the server you link to, and the password hashes of the
routing operators. The server you link to also needs a `connect{}` for you, and an `exempt{}` for your address.

## 5. Check and start

    cd ~/cnircd
    bin/solanum -conftest -configfile etc/ircd.conf          # must print no error
    bin/cnircd-audit etc/ircd.conf leaf                      # must end with "0 difference(s)"; use hub or leaf-webirc if it is one
    bin/solanum -configfile etc/ircd.conf

The paths in `ircd.conf` (`etc/ssl.pem`, `logs/...`) are relative to `~/cnircd`, so start the server from there. Put it in
your init system (a systemd user unit, a cron `@reboot`, pm2) with that working directory so it comes back after a reboot.

## 6. Upgrades

An upgrade of the whole network is started from IRC by an operator with the `oper:update` privilege and needs a small
agent on your server: see [tools/chatnet-update/README.md](../../tools/chatnet-update/README.md). `~/cnircd/update/` holds
it already; one command configures it:

    ~/cnircd/update/install-node.sh --ircd-dir ~/cnircd --seq <number the admin gives you> --restart cron --apply

Until an operator types `UPDATE ON` nothing is upgraded. An older server whose files are not laid out this way
(`etc-live`, `~/cn-update`) keeps working and keeps upgrading; `update/migrate-layout.sh` moves it to this layout.
