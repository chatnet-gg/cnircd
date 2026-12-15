# Contributing to cnircd

cnircd is ChatNet's ircd, built on Solanum. Changes are welcome from anyone who runs or helps run a ChatNet server.

## Build and test

    meson setup build
    ninja -C build
    meson test -C build

Build in a directory inside the checkout (`build/`): some of the tests find their files relative to it. All tests must pass.

## How a change is made

 * One real change per pull request, with a commit message that says *why* (the diff already says what).
 * Our own code lives in `extensions/` with the prefix `cn_` (or in the existing Solanum files when it has to).
   Do not reformat Solanum's code: it makes following Solanum harder ([doc/chatnet/upstream-sync.md](doc/chatnet/upstream-sync.md)).
 * Code is C99, tabs for indentation, no warnings.
 * A change to the standard configuration (`etc/standard/`) reaches every server with the next release: say so in the commit.
 * A change that adds a configuration block or setting is documented in `doc/reference.conf`; a change to what an operator
   types is documented in the help files (`help/`).
 * Add a line to [NEWS.md](NEWS.md) under "cnircd" when a user, an operator or an admin would notice it.

## Reporting a problem

Tell a ChatNet operator on IRC (`#ChatNet`), or open an issue. Security problems: write to the maintainer privately
(abcx@chatnet.gg), not in public.
