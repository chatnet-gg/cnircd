# The ChatNet standard configuration: the same on every server, so it ships with the program and
# is replaced by every new version. A server's own ircd.conf includes one of the role files
# (hub, leaf, leaf-webirc) with a single .include line.
install_data(
  'standard/common.conf',
  'standard/clients.conf',
  'standard/webirc.conf',
  'standard/hub.conf',
  'standard/leaf.conf',
  'standard/leaf-webirc.conf',
  install_dir: confdir / 'standard'
)
