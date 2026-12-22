# The version is written only in dkms.conf.
builtins.head (
  builtins.match ".*\nPACKAGE_VERSION=\"([^\"]*)\".*" (builtins.readFile ../dkms.conf)
)
