# Ratchet Relay Server

> [!WARNING]
> **Not production ready.** Ratchet Relay is under heavy development. The wire protocol, the
> client API, the config and the on-disk formats change without notice, and a new version may need
> a wiped data folder. Do not use it for data you cannot lose.

[![CI](https://github.com/ratchet-relay/ratchet-server/actions/workflows/ci.yml/badge.svg?event=merge_group)](https://github.com/ratchet-relay/ratchet-server/actions/workflows/ci.yml?query=event%3Amerge_group)
[![Nightly tests](https://github.com/ratchet-relay/ratchet-server/actions/workflows/flake-hunt.yml/badge.svg?branch=main)](https://github.com/ratchet-relay/ratchet-server/actions/workflows/flake-hunt.yml)
[![Real clock tests](https://github.com/ratchet-relay/ratchet-server/actions/workflows/real-clock.yml/badge.svg?branch=main)](https://github.com/ratchet-relay/ratchet-server/actions/workflows/real-clock.yml)

## What is Ratchet Relay Server?

Ratchet Relay Server is a transactional event broker written in C11. It gives you the guarantees of a
database transaction log in a message broker. A producer publishes a group of messages in one
transaction. Consumers see it all or not at all, in commit order.

Why use it:

- **Transactional publish** - `BEGIN`, `PUBLISH`, `COMMIT` and `ROLLBACK`. For a "write to my
  database and publish an event" flow, `PREPARE` lets the broker take part in two-phase commit, so
  the event and the database row stay in step.
- **Replicated and highly available** - the transaction log is the replicated log (Raft). A leader
  failure elects a new leader. Topics live in groups, and each group has its own leader and log, so
  the write load spreads over the nodes. An operator can move a leader on purpose
  (`rr_cluster transfer-leader`). Nodes join and leave a running cluster.
- **Push delivery with durable cursors** - one ordered stream per topic subscription. Delivery is
  at-least-once with a `redelivered` flag. Consumers can `SEEK` to a sequence, a time, the earliest
  or the latest message.
- **Idempotent by design** - every message carries a publisher-supplied 16-byte id. A repeated id
  gets a soft `CONFLICT` and does not abort the transaction.
- **Secure by default** - custom binary protocol over mutual TLS 1.3. Client identity is a SPIFFE ID
  with prefix-pattern ACLs that are replicated. Data at rest is encrypted with AES-256-GCM.
- **Extensible** - an extension API with hooks that can check or refuse a publish. The shipped
  `rr_protobuf` extension checks messages against registered Protobuf schemas.
- **Small and operable** - one binary (`rrd`), one INI config file (`rr.conf`), JSON or plain-text
  logs, and admin tools that read their connection from a profile.

Status: pre-release. The broker, replication, groups, client protocol, publish and consume paths
run and are tested (ctest, plus ASan, UBSan and TSan builds). The wire format is not frozen. The
tools use the blocking C client library (`include/ratchet/client/rr_client.h`); it is not packaged
for applications yet. The Linux build has not been verified.

## Requirements

| Need | Minimum |
|------|---------|
| C compiler | C11 (clang or gcc), with `<stdatomic.h>` |
| CMake | 3.20 |
| OpenSSL | 3.5 LTS to 3.x (headers and libraries). Configure refuses 4.x until CI tests it. |
| POSIX threads | POSIX.1-2008 (`pthread`) |
| `openssl` command | Any recent version. `cmake --install` uses it to make default keys. |

The Raft library is vendored in `third_party/raft` and comes from [RedisLabs/raft](https://github.com/RedisLabs/raft). Nothing else needs to be installed.

Platforms: Linux (primary) and macOS (development). Windows is not supported.

## Build

### Linux

```sh
cmake -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/opt/ratchet-server
cmake --build build -j
ctest --test-dir build --output-on-failure
cmake --install build
```

If CMake does not find OpenSSL 3.5 to 3.x, add `-DOPENSSL_ROOT_DIR=/path/to/openssl`.

### macOS

```sh
brew install cmake openssl@3
cmake -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$HOME/ratchet-server" \
	-DOPENSSL_ROOT_DIR="$(brew --prefix openssl@3)" \
	-DCMAKE_OSX_SYSROOT=/Library/Developer/CommandLineTools/SDKs/MacOSX15.sdk
cmake --build build -j
ctest --test-dir build --output-on-failure
cmake --install build
```

The `CMAKE_OSX_SYSROOT` line works around a linker error with the newest default SDK. Drop it if
your build links without it.

### Build options

| Option | Default | Effect |
|--------|---------|--------|
| `-DCMAKE_INSTALL_PREFIX=<dir>` | system default | Install base folder. Set it here, not with `cmake --install --prefix`: see below. |
| `-DRR_BUILD_TESTS=ON\|OFF` | ON | Build the unit tests. |
| `-DRR_WERROR=ON\|OFF` | ON | Treat warnings as errors. |
| `-DRR_TEST_HOOKS=ON` | OFF | Compile the test-only switches of the server, which most server tests need. For test builds only: see [Test builds](#test-builds). |
| `-DRR_BENCH=ON` | OFF | Build `rr_bench` and the counters it reads. For developers. |
| `-DRR_SANITIZE=ON` | OFF | Build with ASan and UBSan. |
| `-DRR_PACKAGE=ON` | OFF | Build for a `.deb` or `.rpm`: no rpath in the tools. Set by `cmake -C cmake/package_deb.cmake` or `package_rpm.cmake`; refused with keys, test hooks or a prefix other than `/usr`. |
| `-DRR_INSTALL_KEYS=ON\|OFF` | ON | Make a KEK, two CAs and a node certificate on install. |
| `-DRR_KEYS_NODE_HOST=<host>` | `localhost` | Host that peers dial, in the node certificate made on install. |
| `-DRR_KEYS_NODE_PORT=<n>` | 7443 | Node port in that certificate. Match `listen_port`. |
| `-DRR_KEYS_DOMAIN=<domain>` | `example.org` | Trust domain of that certificate: `spiffe://<domain>/node/<host>:<port>`. |
| `-DRR_KEYS_DAYS=<n>` | 365 | Certificate validity in days. |
| `-DRR_INSTALL_{BIN,SBIN,SYSCONF,LIB,INCLUDE,DATA,LOG,RUN,EXT,DOC,MAN}DIR=<dir>` | see below | Folder inside the prefix. |

Install layout. With a prefix that you give (other than `/`), the layout is flat: `bin/rrd`,
`etc/` (`rr.conf.example`, keys, TLS files), `var/data/`, `var/` (log and pid file),
`lib/extensions/`, `lib/`, `include/`, `share/man/` (the manual pages) and `share/doc/ratchet/`
(`LICENSE`, `LICENSE.Apache-2.0`, `LICENSING.md`, `NOTICE` and `LICENSE.raft`). With the default prefix or `/`, it is the system layout: `etc/ratchet/`,
`var/lib/ratchet/`, `var/log/ratchet/` and `var/run/ratchet/`.

The layout and the default paths built into `rrd` come from the prefix at configure time. A
build folder that you configure again with another prefix chooses the layout again; a folder that
you set with `-DRR_INSTALL_...DIR` keeps its value. `cmake --install --prefix` with another prefix
installs the configured layout under it, and the install warns.

The install puts two pkg-config modules in `lib/pkgconfig/` (the libraries folder):
`librr_client` for the client library and `librr_protobuf` for the Protobuf schema library. A
program finds the headers and the library with `pkg-config --cflags --libs librr_client`; add
`lib/pkgconfig` of the install to `PKG_CONFIG_PATH` when the prefix is not one that pkg-config
searches. The paths in them come from the configure-time prefix, as above.

The client library file carries the minor version: `librr_client.so.0.1` (`librr_client.0.1.dylib`
on macOS), so a program built against 0.1 loads any 0.1.x release and no other minor. The header
`ratchet/client/rr_client.h` states how its objects and results are made, read and freed;
`RELEASING.md` states what a patch release may change.

### Test builds

The build above is the production build. It has no test-only code: `RR_TEST_HOOKS` is off by
default. Some tests reach into the server through test-only switches (cut a link, shorten a
timeout, read internal state), and those switches are compiled only with `-DRR_TEST_HOOKS=ON`.

- Without the option, the tests that need the switches are not built or are skipped, and CMake
  prints a warning that says so. This leaves out most tests of the server: the cluster cases
  (`server_cluster`), the client cases (`server_client`), `server_probe`, `server_health`,
  `acl_groups` and `bench_groups_smoke`.
- To run every test, use a build folder of its own with the option on:

```sh
cmake -B build-test -DRR_TEST_HOOKS=ON && cmake --build build-test -j
ctest --test-dir build-test --output-on-failure
```

- Never install or run in production a build that has `RR_TEST_HOOKS=ON`.

Sanitizer and thread-sanitizer builds are test builds too:

```sh
cmake -B build-san -DRR_TEST_HOOKS=ON -DRR_SANITIZE=ON && cmake --build build-san && \
	ctest --test-dir build-san
cmake -B build-tsan -DRR_TEST_HOOKS=ON -DCMAKE_C_FLAGS="-fsanitize=thread -g" \
	-DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread" && cmake --build build-tsan
```

## Starting a Ratchet Relay Server

The steps below start a single node. Replace `/opt/ratchet-server` with your install prefix. For a
node on your own machine, see [Local development](#local-development).

### 1. Install

`cmake --install` makes these files. It never overwrites a file that exists.

- `etc/rr.conf.example`: the sample config, with paths already set to your prefix.
- `etc/keys/kek.bin`: the key-encryption key. It is 32 random bytes with mode 0600.
- `etc/tls/nodes-ca.pem` and `etc/tls/clients-ca.pem`: one CA for nodes and one for clients. The CA
  private keys are in `etc/tls/ca/`. Keep them private, or move them off the host. The client CA
  allows one intermediate CA below it (`pathlen:1`, for `rr_certgen intermediate`); the node CA
  allows none (`pathlen:0`). An install keeps a CA that exists, and warns when the kept client CA
  allows no intermediate: see [Replace a client CA that allows no
  intermediate](#replace-a-client-ca-that-allows-no-intermediate).
- `etc/tls/server.pem` and `server.key`: the certificate of this node, for the address
  `-DRR_KEYS_NODE_HOST`:`-DRR_KEYS_NODE_PORT` (default `localhost:7443`).

The `openssl` command must be on the `PATH` at install time. Without it, no keys are made.

### 2. Configure

```sh
cp /opt/ratchet-server/etc/rr.conf.example /opt/ratchet-server/etc/rr.conf
```

Edit `rr.conf`. Every setting has a comment above it. The ones you will usually change:

| Section | Setting | Why |
|---------|---------|-----|
| `[server]` | `server_role` | `standalone` (default), `clustered`, or `read_replica` (serves consumers, never votes). |
| `[server]` | `listen_addr`, `listen_port` | Where the mTLS listener binds (default `0.0.0.0:7443`). |
| `[server]` | `accept_clients` | `false` refuses clients other than admin and monitor principals. |
| `[security]` | `admin_principal` | SPIFFE ID that may create topics and set ACLs while no ACL rule exists. |
| `[security]` | `file_encryption_enabled` | `true` (default) needs `kek_path`. It cannot be turned off later. |
| `[logging]` | `level`, `format` | The sample sets `trace`. Use `info`, and `json` for a log collector. |
| `[resources]` | `network_threads` | Event-loop threads for client connections (built-in default 2; the sample sets 4). |
| `[resources]` | `node_connection_threads` | Clusters: 1 (default) saves cores; more commit large messages sooner. |
| `[resources]` | `client_worker_threads` | Run extension commands, `SAMPLE` and `SEEK` by time (default 2). |
| `[resources]` | `writer_threads` | Per data group: 0 (default) writes segment files on the store thread of the group; 1 or more on writer threads. |

A relative path in `rr.conf` resolves against the data directory, not the config folder. A setting
marked "Reloads with SIGHUP" changes at run time: edit the file, then run `rr_ctl reload`.

Threads of a node: client connections run on `network_threads` event-loop threads, and the
connections to the other nodes on `node_connection_threads` event-loop threads. One listener thread
accepts connections and runs their handshakes on an event loop, and one thread resolves node
addresses, whatever the size of the cluster. Extension commands, `SAMPLE` reads and `SEEK` by time
run on `client_worker_threads` threads. Each group, the cluster group included, has its own log
flusher thread, and each data group has `writer_threads` segment writer threads. One thread per
node builds the indexes of each full segment file.

`admin_principal` is a bootstrap identity: it may create topics and set ACLs, but it may not publish
or consume, and it counts only while no ACL rule exists. Give the admin a rule first:
`rr_acl create-principal --grant='*:all' ID`.

Client certificates: make them with `rr_certgen`, which signs with `etc/tls/ca/clients-ca.key` (see
[Local development](#local-development)). The client identity is the SPIFFE URI SAN of its
certificate. The path `/node/` is reserved for node certificates.

### 3. Run

```sh
/opt/ratchet-server/bin/rr_ctl start
```

`rr_ctl` starts `rrd` in the background and waits until it runs. Its other commands are `stop`,
`restart`, `reload`, `status` and `check-config`; `rr_ctl --help` lists them.

With no options, `rrd` reads `etc/rr.conf` and keeps its data in `var/data` under the prefix (in
the system layout: `etc/ratchet/rr.conf` and `var/lib/ratchet`). `rrd` creates the data directory,
with the transaction log (`txlog/`), the topic segments and the index folders. Other ways to start:

```sh
rrd --config=/etc/ratchet/rr.conf                      # this config file
rrd -D /var/lib/ratchet                                # reads /var/lib/ratchet/rr.conf
RRDATA=/var/lib/ratchet rrd                            # same, from the environment
rrd --config=/etc/ratchet/rr.conf -D /var/lib/ratchet  # config here, data there
rrd --check                                            # check the config and start nothing
rrd --version                                          # print the version: 0.1-dev+<commit> on main
```

Rules at startup:

- The KEK file must be a regular file of exactly 32 bytes with mode 0600 or tighter. If not, `rrd`
  logs the reason and exits with status 1.
- A config error prints `rrd: config error: ...` and exits with status 1. A bad command line exits
  with status 2.
- The data directory, `txlog_dir` and `data_dir` are each locked with a file `rrd.lock`: a second
  `rrd` on one of these folders does not start, whatever its other folders are.
- The pid file of a running `rrd` is locked: a second `rrd` with the same `pid_file` does not start.

Success looks like `rrd ready` in the log (`var/rrd.log` under the prefix).

To stop `rrd`, run `rr_ctl stop`, or send `SIGINT` or `SIGTERM`. It shuts down in steps and exits
with status 0. Each step is logged as a `WARN` line that starts with `shutdown:`, and the last line
is `shutdown complete`. While a step takes long, the log repeats it every 5 seconds. A second signal
does not cut the shutdown short: it logs the current step and the shutdown goes on. `SIGHUP`
reloads the config file and opens the log file again.

A `SIGKILL` or a crash is safe too: the next start replays the log from the last checkpoint. The
checkpoint is saved every `checkpoint_interval` with a default of 30 seconds, and at a clean stop.

Each group folder under `txlog/` holds `meta.mta` (the checkpoint) and `vote.mta` (the Raft term
and vote of this node, saved at each change before it is answered). Never delete or copy
`vote.mta` by hand: a copy that has a saved member list and no good `vote.mta` is held out as a lost
copy, since its vote cannot be guessed. A data directory written before `vote.mta` existed opens
this way too: remake it.

### 4. Admin tools

Each tool has `--help`, and each command has its own (`rr_topic create-topic --help`). Each tool
also has a manual page (`man rr_cluster`, `man rrd`); add the `share/man` folder of a prefix
outside the system to `MANPATH`.

| Tool | What it does |
|------|--------------|
| `rr_ctl` | Start, stop, reload and check a node on this host. |
| `rr_certgen` | Make a client certificate and profile, a node certificate (`rr_certgen node`), or an intermediate client CA (`rr_certgen intermediate`). |
| `rr_topic` | Create, change, list, sample and drop topics; enable extensions on a topic. |
| `rr_acl` | Give principals rules on topics (`TOPIC:ACTIONS`, with prefix patterns). |
| `rr_publish` | Publish one message and wait for its commit. |
| `rr_health` | Health of one node: ok, degraded or unhealthy, with reasons. |
| `rr_cluster` | Found a cluster; add, promote and drop nodes; list nodes and groups; move a leader. |
| `rr_protobuf` | Register and manage the schemas of the `rr_protobuf` extension. |
| `ratchetize` | Start a new extension project. |

The tools that call a node take the connection options `--host`, `--port`, `--cert`, `--key`,
`--ca`, `--server-id` and `--timeout`, or read them from a profile (see
[Profiles](#profiles)). A long option takes its value after `=`: `--host=node1`.

A tool tries a request again, within `--timeout`, when the node did not take it: busy, no leader
yet, or stopping (then on a new connection to `--host`, so a restart of that node is waited out).
A request with no answer is never sent again: its outcome is unknown. `rr_health` is a probe and
asks once.

Every tool gives each exit code one meaning, so a script can read any of them the same way:

| Code | Meaning |
|------|---------|
| 0 | Done, or the state is ok. |
| 1 | Failed: the node refused, the input is bad, or a local error (a file that cannot be read). Running it again gives the same answer. |
| 2 | The command line is wrong. |
| 3 | No answer: no connection, the TLS handshake failed, or a timeout. A change that was sent may be done: look before you run it again. `rr_ctl status`: `rrd` is not running. |
| 4 | Committed and it stays, but it did not finish within the wait (`rr_cluster start-cluster --healthy-wait`, `transfer-leader -t`, `rr_ctl stop --stop-timeout`). |
| 5 | Dry run: nothing changed. Run it again with `--force`. |
| 6 | Degraded: it works, but not fully (`rr_health`, `rr_cluster list-nodes`, `list-groups`; `rr_bench` over a budget). |
| 7 | Unhealthy (`rr_health`, `rr_cluster list-nodes`). |
| 8 | Not taken: the node was busy or stopping until `--timeout` ran out. Nothing changed: run it again. |
| 10 | Skipped: nothing was looked at (`ratchetize --register` with no `rrd` or `rr.conf`). |

### 5. Run a three-node cluster

Every node needs its own data directory and a node certificate whose URI SAN is its address,
`spiffe://DOMAIN/node/HOST:PORT`. All nodes must share one node CA (`peer_tls_ca`) and one client CA
(`tls_ca`): install once, copy `etc/tls/` with its `ca/` folder to the other nodes, and make each
node certificate there.

1. On each node, make its certificate, then point `tls_cert` and `tls_key` in `rr.conf` at it:
   `rr_certgen node --host=node2.example.com --port=7443 --domain=example.org --generate-key`.
2. Set `server_role = clustered` and `admin_principal` on each node, and start each one. A node with
   no saved member list waits in the forming state.
3. Found the cluster from any host that holds the admin certificate:

   ```sh
   rr_cluster start-cluster --node=node1.example.com:7443 --node=node2.example.com:7443 \
   	--node=node3.example.com:7443
   ```

   It exits 0 when every node reports healthy, and 4 when the nodes committed but the health wait
   ended first. `rr_cluster list-nodes` and `rr_cluster list-groups` show the members and the
   leader of each group.
4. Give the admin its rule: `rr_acl create-principal --grant='*:all' ID`.

A write sent to a follower is redirected to the leader, and the tools follow the redirect. To add a
node later, start it forming and run `rr_cluster add-node --node=HOST:PORT`: it becomes a voter
once it has caught up (`--read-only` keeps it non-voting). `rr_cluster drop-node` removes a node;
move a leader off it first with `rr_cluster transfer-leader`.

A forming node may be stopped and started again, also with a certificate for a new address: it
keeps waiting. A member's id comes from the address in its certificate, so a member that moves is a
new node: drop the old address with `rr_cluster drop-node`, empty its data folder, start it with the
new certificate and run `rr_cluster add-node` for the new address.

A standalone node may be restored from a copy of its folders, such as a disk snapshot taken while
it was stopped or with every folder at the same instant. A cluster node may not: an older copy
does not know what it had acknowledged, so it can elect a leader that lacks committed entries. To
bring back a cluster node, drop it, empty its folders and add it again as above.

## Container image

Each release pushes `ghcr.io/ratchet-relay/ratchet-server:<version>` (as `v0.1.0`) for linux/amd64
and linux/arm64. A version tag never moves; `latest` follows the newest release that is not a
pre-release. Pin a version or a digest.

The image runs `rrd --config=/etc/ratchet/rr.conf -D /var/lib/ratchet` in the foreground
(entrypoint `rrd`, the rest is the default command), as the user `ratchet` (UID 10001, GID 10001). It holds `rrd`, the admin tools, `rr_certgen` with
`openssl`, the `rr_protobuf` extension and the license files in `/usr/share/doc/ratchet/`. It holds
no keys: mount them.

| Path | What |
|------|------|
| `/etc/ratchet/rr.conf` | Config. The built-in one is `rr.conf.example` with the log on stderr at level `info` and no pid file. |
| `/etc/ratchet/tls/` | `server.pem`, `server.key`, `clients-ca.pem`, `nodes-ca.pem` |
| `/etc/ratchet/keys/kek.bin` | The KEK: 32 bytes, mode 0600, owned by UID 10001 |
| `/var/lib/ratchet` | Data directory (a volume) |

```sh
docker run -d -p 7443:7443 \
	-v ./tls:/etc/ratchet/tls:ro -v ./keys:/etc/ratchet/keys:ro \
	-v ./rr.conf:/etc/ratchet/rr.conf:ro -v rr-data:/var/lib/ratchet \
	ghcr.io/ratchet-relay/ratchet-server:v0.1.0
```

### Other locations

Arguments after the image name replace `--config=/etc/ratchet/rr.conf -D /var/lib/ratchet`:
`--config` names the config file and `-D` the data directory. Everything else is in the config:
`data_dir` and `txlog_dir` (relative to the data directory), `tls_cert`, `tls_key`, `tls_ca`,
`peer_tls_ca`, `kek_path`, `extension_path`, the log `file` and the `pid_file`.

```sh
docker run -d -p 7443:7443 \
	-v ./rr.conf:/var/rr.conf:ro -v /srv/rr-data:/var/lib/data \
	-v ./tls:/etc/ratchet/tls:ro -v ./keys:/etc/ratchet/keys:ro \
	ghcr.io/ratchet-relay/ratchet-server:v0.1.0 --config=/var/rr.conf -D /var/lib/data
```

The data directory must be writable by UID 10001: `chown 10001:10001 /srv/rr-data` on the host, or
`fsGroup: 10001` in Kubernetes. A new Docker volume at a path that is not in the image belongs to
root, and `rrd` cannot write to it. In Kubernetes, `args:` replaces the default command and keeps
the entrypoint.

`tools/test_image.sh <image>` checks an image: it makes throwaway keys, starts the server and asks
`rr_health`. Build one locally with `docker build -t rr:local .`.

## Local development

One node on your machine, and client profiles so that the tools need no connection flags.

### 1. Install to a folder of your own

Add the macOS options from [Build](#macos) on a Mac.

```sh
cmake -B build -DCMAKE_INSTALL_PREFIX="$HOME/ratchet-dev"
cmake --build build -j
cmake --install build
export PATH="$HOME/ratchet-dev/bin:$PATH"
cp "$HOME/ratchet-dev/etc/rr.conf.example" "$HOME/ratchet-dev/etc/rr.conf"
```

In `$HOME/ratchet-dev/etc/rr.conf`, set your admin identity in `[security]`, and listen on this
machine only in `[server]`. Port 7443 must be free.

```ini
admin_principal = spiffe://example.org/rr/admin
listen_addr = 127.0.0.1
```

### 2. Make your admin profile

```sh
rr_certgen --spiffe-id=spiffe://example.org/rr/admin --generate-key --profile=default \
	--node=localhost:7443
```

`rr_certgen` signs with the client CA that the install made. It writes the certificate, the key, the
server CA and `profile.conf` to `~/.config/ratchet/profiles/default/` (under `$XDG_CONFIG_HOME`
when it is set), and prints the next steps.

### 3. Start the node and give the admin its rights

```sh
rr_ctl start
rr_acl create-principal --grant='*:all' spiffe://example.org/rr/admin
```

`admin_principal` counts only while no ACL rule exists, so the first rule gives the admin all
rights. `admin_principal` gives no publish or consume: without that rule, the admin can create a
topic but not publish to it.

### 4. Use it

```sh
rr_topic create-topic orders
rr_publish --id=0123456789abcdef0123456789abcdef --value=hello orders
rr_topic sample-topic orders
```

### 5. Add an application identity

An application gets its own certificate and only the rights it needs:

```sh
rr_certgen --spiffe-id=spiffe://example.org/app/orders --generate-key --profile=orders \
	--node=localhost:7443
rr_acl create-principal --grant=orders:publish,consume spiffe://example.org/app/orders
rr_publish --profile=orders --id=11111111111111111111111111111111 --value=from-app orders
RR_PROFILE=orders rr_topic list-topics
```

In a cluster, a new or changed rule reaches each node when that node applies it, a short time after
`rr_acl` returns. Until then that node still answers with the old rules, so a client that connects
to it at once can get `DENIED`. Give a new rule a moment before the application starts, or let the
application try again after a `DENIED` for a short while. A revoke works the same way: each node
ends the streams it serves when it applies the change.

### 6. Stop, or start from nothing

```sh
rr_ctl stop
rm -rf "$HOME/ratchet-dev/var/data"   # every topic, message and ACL rule
rr_ctl start                          # then run step 3 again
```

### Profiles

A profile is a folder `~/.config/ratchet/profiles/NAME/` with a `profile.conf`:

```ini
cert = admin.crt
key = admin.key
ca = server-ca.crt
host = localhost
port = 7443
```

The keys are `host`, `port`, `cert`, `key`, `ca`, `server_id` and `timeout` (seconds). A relative
path starts at the profile folder, so the folder can be moved. A tool takes the profile named by
`--profile=NAME`, else by `RR_PROFILE`, else the profile `default` when it exists and no `--cert`,
`--key` or `--ca` is given. A flag on the command line beats the profile.

For a service on another host, the admin runs `rr_certgen` with `--out-dir=DIR` instead of
`--profile`, and copies the folder to the service as `~/.config/ratchet/profiles/NAME/`. Without
`--generate-key`, `rr_certgen` prints the command with which the service makes its own key, so the
key never leaves the service.

A certificate lasts 365 days by default (`--days=N`, 1 to 3650). To renew it, run the same
`rr_certgen` command again with `--force`. A node that refuses a certificate, because it trusts
another client CA or the certificate expired, closes the connection: the tool reports `connection
failed or closed` and prints a hint with the command that shows the end date of the certificate.

### An intermediate CA for a service that issues client certificates

A service such as the Ratchet UI can issue short-lived client certificates itself, under an
intermediate CA that the admin signs with the client CA. The service makes the key and a request;
the admin signs it:

```sh
rr_certgen intermediate --csr=ui.csr --name=ui-intermediate --domain=example.org --days=90
```

It writes `ui-intermediate.crt` and `ui-intermediate-chain.pem` (the intermediate, then the client
CA). Give the chain file to the service. A client certificate it issues connects with the
intermediate after it in its certificate file. The intermediate can sign no further CA, and with
`--domain` only client IDs `spiffe://example.org/...` (exactly that host). `rr_certgen` refuses
when `peer_tls_ca` is empty, because nodes would then trust the client CA and the intermediate
could make node certificates. It reads `--config=FILE`, else the `rr.conf` of the install, and
refuses when it finds neither: on an admin host with no node config, pass a copy of a node's
`rr.conf`.

Warning: whoever holds the intermediate key can make any client ID that its constraint allows,
admin IDs included, and the intermediate stays valid until it expires: there is no revocation yet.
Keep `--days` short and the key in a key store.

`rr_certgen intermediate` refuses a client CA with `pathlen:0`, because a client certificate under
the intermediate would then fail with "path length constraint exceeded". Show the limit of your
client CA with:

```sh
openssl x509 -in /opt/ratchet-server/etc/tls/clients-ca.pem -noout -ext basicConstraints
```

### Replace a client CA that allows no intermediate

`cmake --install` keeps a client CA that exists. When that CA shows `pathlen:0`, replace it as
below. Nodes trust the old and the new CA during the move, so clients keep working while you reissue
their certificates. In a cluster, give every node the same CA files and `tls_ca`.

1. Keep the old CA under another name, and make the new one. Give it another CN than the old CA:
   with two CAs of one name in a file, a node can check a certificate against the wrong one and
   refuse it.

   ```sh
   cd /opt/ratchet-server/etc/tls
   mv clients-ca.pem clients-ca-old.pem
   mv ca/clients-ca.key ca/clients-ca-old.key
   cat > ca/ca.cnf << 'EOF'
   [req]
   distinguished_name = dn
   x509_extensions = ca_ext
   [dn]
   [ca_ext]
   subjectKeyIdentifier = hash
   authorityKeyIdentifier = keyid:always
   EOF
   (umask 077 && openssl req -x509 -config ca/ca.cnf -newkey ec -pkeyopt ec_paramgen_curve:P-256 \
     -nodes -keyout ca/clients-ca.key -out clients-ca.pem -subj "/CN=rr client ca 2" -days 365 \
     -addext "basicConstraints=critical,CA:TRUE,pathlen:1" \
     -addext "keyUsage=critical,keyCertSign,cRLSign")
   cat clients-ca.pem clients-ca-old.pem > clients-ca-both.pem
   ```

   The `-config` file keeps the CA to one Basic Constraints extension: without it, an `openssl`
   program of version 1.1.1 adds a second one from its own default config, and OpenSSL 3.5 refuses
   that CA. Check that the command prints one line:

   ```sh
   openssl x509 -in clients-ca.pem -noout -text | grep 'X509v3 Basic Constraints'
   ```

2. Set `tls_ca = /opt/ratchet-server/etc/tls/clients-ca-both.pem` in `rr.conf` and run
   `rr_ctl reload`.
3. Make each client certificate again with `rr_certgen ... --force`: it signs with the new CA.
4. When every client has its new certificate, set `tls_ca` back to `clients-ca.pem`, run
   `rr_ctl reload`, and delete `clients-ca-old.pem`, `ca/clients-ca-old.key` and
   `clients-ca-both.pem`. A certificate from the old CA no longer connects.

## License

The server (`rrd`, the tools and everything not listed below) is under the GNU Affero General
Public License v3.0 only (`LICENSE`). The client library and the code compiled into it, the
extension API headers and the `rr_protobuf` extension are under the Apache License 2.0 (`LICENSES/Apache-2.0.txt`). An
extension that uses only the extension API headers may have any license. `LICENSING.md` lists
which files have which license, and each source file names its license in its first line.

Contributions need a signed Contributor License Agreement: see `CONTRIBUTING.md`.
Ratchet Relay™ is a trademark of Will Fitch: see `TRADEMARKS.md`.
