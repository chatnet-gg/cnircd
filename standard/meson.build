# The ChatNet standard configuration: the same on every server, so it ships with the program and
# is replaced by every new version. A server's own ircd.conf includes one of the role files
# (hub, leaf, leaf-webirc) with a single .include line. It is installed next to bin/ and modules/,
# NOT in etc/: etc/ is the server's own, and an upgrade points the new version's etc/ at it.
# The ircd runs with the installation as its working directory, which is how "standard/leaf.conf" is found.
install_data(
  'common.conf',
  'classes.conf',
  'swhois.conf',
  'clients.conf',
  'webirc.conf',
  'hub.conf',
  'leaf.conf',
  'leaf-webirc.conf',
  install_dir: prefix / 'standard'
)
