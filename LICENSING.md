# Licensing

Ratchet Relay Server has two licenses. Each source file names its license in its first line
(`SPDX-License-Identifier`), and the `license_map` test checks that the tags follow this file.

## GNU Affero General Public License v3.0 only (the default)

Everything not listed below: the server `rrd`, its modules (`storage`, `schema`, `consensus`,
`txn`, `meta`, `delivery`, `net` apart from the client frames, `abi` apart from the extension API
headers, `server`, `config`), the admin tools, the tests, the build files,
the configuration example and the documents. Text: `LICENSE` (also `LICENSES/AGPL-3.0-only.txt`).

## Apache License 2.0

The client library `rr_client` and all code compiled into it, so that applications may link it
under any license, the files an extension builds against, and the shipped extension
`rr_protobuf`. Text: `LICENSES/Apache-2.0.txt`.

- `src/core/`, `src/platform/`, `src/crypto/`, `src/format/`, `src/client/`
- `include/ratchet/core/`, `include/ratchet/platform/`, `include/ratchet/crypto/`,
  `include/ratchet/format/`, `include/ratchet/client/`
- The client frame codecs in `src/net/`: `frame.c`, `client_frame.c` and every
  `client_*_frame.c`, with `net_row_internal.h` and `net_address_internal.h`
- `include/ratchet/net/protocol.h`, `include/ratchet/net/frame.h`,
  `include/ratchet/net/client_frame.h`
- The extension API: `include/ratchet/abi/rr_ext.h`, `include/ratchet/abi/rr_ext_hooks.h`
- The shipped extension `rr_protobuf`: `src/extension/rr_protobuf/` (the module that `rrd` loads
  and the `rr_protobuf` library). Its tests and the `rr_protobuf` admin tool are not part of it.
- The extension kit: `tools/ratchetize.in`, `tools/RatchetExtConfig.cmake.in`, and
  `tools/cli_common.sh`, the option parser pasted into `ratchetize` and the other bash tools. The
  files that `ratchetize` makes for a new extension belong to whoever runs it.
- `cmake/rr_lib.pc.in`, the template of the installed pkg-config files of `librr_client` and
  `librr_protobuf`.

An Apache-2.0 file includes only Apache-2.0 files.

## Third-party code

`third_party/raft/`: the Raft library by Willem-Hendrik Thiart, under its BSD license
(`third_party/raft/LICENSE`).

## Additional permission for extensions (GNU AGPL v3, section 7)

An extension is a shared object that `rrd` loads at run time and that uses no interface of the
server other than those declared in `include/ratchet/abi/rr_ext.h` and
`include/ratchet/abi/rr_ext_hooks.h`. As an additional permission under section 7 of the GNU
Affero General Public License version 3, the copyright holders of Ratchet Relay Server permit you
to combine the server with an extension and to convey that combination, and to license the
extension under terms of your choice. The server itself, and any change to it, stays under the
GNU Affero General Public License version 3. This permission does not cover an extension that
uses other headers or code of the server.
