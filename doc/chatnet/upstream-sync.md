# Staying in sync with Solanum

Run `./tools/sync-upstream.sh` to rebase these patches onto the latest
upstream Solanum -- it stops for you to resolve by hand if a patch no
longer applies cleanly. A GitHub Action can also run this on a
schedule and open a PR automatically; see the repo settings if one
isn't already configured.

Note that a patch can become obsolete rather than conflict -- e.g. the
original "real build date" patch here was dropped entirely once
upstream shipped its own proper fix for the same `__DATE__` placeholder
issue (see commit history around 2026-08-20's sync). Always check
*why* a patch no longer applies, not just whether it does.
