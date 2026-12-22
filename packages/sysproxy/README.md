# sysproxy

`snapshot()` returns `Configured(SystemProxySnapshot)`, `Unconfigured`, `Unsupported`,
or `ReadError(String)`. Endpoint and bypass strings are for the caller to interpret.
The package only reads settings. It does not fetch or execute PAC files, perform automatic
discovery, resolve addresses, or contact a proxy.

- macOS reads the top-level system settings from CFNetwork.
- Windows reads the current user's Internet Options through WinHTTP. A bare proxy entry
  is returned as `default_proxy`, and `proxy_spec` preserves the complete OS string.
- Linux reads the user's `kioslaverc` under the KDE desktop. On other desktops it tries
  the GNOME GSettings schema through dynamically loaded GIO, then the KDE file if the
  library or schema is absent. An absent user file and no GSettings schema report
  `Unconfigured`. KDE environment-mode values are variable names.
- Android and iOS report `Unsupported`.
