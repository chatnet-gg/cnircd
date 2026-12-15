# The network update agent and its scripts: installed into <prefix>/update/, the one closed folder that holds
# everything the update needs (see README.md there). install-node.sh then configures it for a node.
update_dir = prefix / 'update'

install_data(
  'cn-update-agent',
  'node-build.sh',
  'node-upgrade.sh',
  'node-downgrade.sh',
  'node-lib.sh',
  'install-node.sh',
  'migrate-layout.sh',
  install_dir: update_dir,
  install_mode: 'rwxr-xr-x',
)
install_data('allowed_signers', 'README.md', install_dir: update_dir)

# where the agent keeps its state (created empty; never touched by a later install)
foreach d : ['spool', 'releases', 'src', 'local-modules']
  install_emptydir(update_dir / d)
endforeach
