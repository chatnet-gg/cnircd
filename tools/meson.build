tools_inc = include_directories('../include')

tools = {
  'mkpasswd': [librb_dep, crypt_dep],
  'mkfingerprint': [librb_dep],
}
foreach name, deps : tools
  executable('solanum-' + name,
    name + '.c',
    dependencies: deps,
    include_directories: tools_inc,
    install: true,
    install_rpath: rpath,
  )
endforeach

# the read-only comparison of a server's ircd.conf with the ChatNet standard
install_data('chatnet-audit.py', install_dir: bindir, install_mode: 'rwxr-xr-x', rename: 'cnircd-audit')
subdir('chatnet-update')
