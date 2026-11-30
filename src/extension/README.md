# Extensions

This folder holds the extensions that ship with the repository. The extension API is in
`include/abi/rr_ext.h` and its loader is in `src/abi/`.

Names that start with `rr_` are reserved for the extensions in this folder.

Planned: `rr_extended_stats`, an enhanced statistics extension, like `pg_stat_statements` for PostgreSQL. It collects
statistics across the whole server through the hooks of the API. It may run its own thread to sync
the statistics to a file or table and serve queries. Not built yet.

An extension is a shared object. It is not part of the CMake build until the first one exists.

## Making an extension

After `cmake --install`, run `ratchetize <name> [path]`. It writes `CMakeLists.txt`, `<name>.h`,
`<name>.c`, `README.md` and `.gitignore` into `path` (default: the current folder) and refuses to
overwrite a file. The install of the new extension copies the module to `<prefix>/lib/extensions`
and updates `rr.conf` (or `rr.conf.example`): the `extension = <file>.so` line, and the settings that the extension exports. See `ratchetize --help`. Edit `rr.conf` by hand. The source is `tools/ratchetize.in`.
