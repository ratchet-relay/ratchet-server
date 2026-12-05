# Ratchet Relay Server

## What is Ratchet Relay Server?

Ratchet Relay Server is a transactional event broker written in C11. It gives you the guarantees of a
database transaction log in a message broker. A producer publishes a group of messages in one
transaction. Consumers see it all or not at all, in commit order.

Why use it:

- **Transactional publish** - `BEGIN`, `PUBLISH`, `COMMIT` and `ROLLBACK`. For a "write to my
  database and publish an event" flow, `PREPARE` lets the broker take part in two-phase commit, so
  the event and the database row stay in step.
- **Replicated and highly available** - the transaction log is the replicated log (Raft). A leader
  failure elects a new leader. A new node joins as a non-voting member and is promoted later.
- **Push delivery with durable cursors** - one ordered stream per topic subscription. Delivery is
  at-least-once with a `redelivered` flag. Consumers can `SEEK` to a sequence, a time, the earliest
  or the latest message.
- **Idempotent by design** - every message carries a publisher-supplied 16-byte id. A repeated id
  gets a soft `CONFLICT` and does not abort the transaction.
- **Secure by default** - custom binary protocol over mutual TLS 1.3. Client identity is a SPIFFE ID
  with prefix-pattern ACLs that are replicated. Data at rest is encrypted with AES-256-GCM.
- **Small and operable** - one binary (`rrd`), one INI config file (`rr.conf`), JSON or plain-text logs and a load-time extension API for log sinks.

Status: pre-release. The broker, replication, client protocol, publish and consume paths run and are
tested (ctest, plus ASan, UBSan and TSan builds). Nothing is benchmarked yet, the wire format is not
frozen, there is no client SDK yet, and the Linux build has not been verified.

## Requirements

| Need | Minimum |
|------|---------|
| C compiler | C11 (clang or gcc), with `<stdatomic.h>` |
| CMake | 3.20 |
| OpenSSL | 3.5 LTS or newer (headers and libraries) |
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

If CMake does not find OpenSSL 3.5, add `-DOPENSSL_ROOT_DIR=/path/to/openssl`.

### macOS

```sh
brew install cmake openssl
cmake -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$HOME/ratchet-server" \
	-DOPENSSL_ROOT_DIR="$(brew --prefix openssl)" \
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
| `-DRR_BENCH=ON` | OFF | Build `rr_bench` and the counters it reads. For developers. |
| `-DRR_SANITIZE=ON` | OFF | Build with ASan and UBSan. |
| `-DRR_INSTALL_KEYS=ON\|OFF` | ON | Make a KEK, two CAs and a node certificate on install. |
| `-DRR_KEYS_NODE_HOST=<host>` | `localhost` | Host that peers dial, in the node certificate made on install. |
| `-DRR_KEYS_NODE_PORT=<n>` | 7443 | Node port in that certificate. Match `listen_port`. |
| `-DRR_KEYS_DOMAIN=<domain>` | `example.org` | Trust domain of that certificate: `spiffe://<domain>/node/<host>:<port>`. |
| `-DRR_KEYS_DAYS=<n>` | 365 | Certificate validity in days. |
| `-DRR_INSTALL_{BIN,SBIN,SYSCONF,LIB,INCLUDE,DATA,LOG,RUN,EXT}DIR=<dir>` | see below | Folder inside the prefix. |

Install layout. With a prefix that you give (other than `/`), the layout is flat: `bin/rrd`,
`etc/` (`rr.conf.example`, keys, TLS files), `var/data/`, `var/` (log and pid file),
`lib/extensions/`, `lib/` and `include/`. With the default prefix or `/`, it is the system layout:
`etc/ratchet/`, `var/lib/ratchet/`, `var/log/ratchet/` and `var/run/ratchet/`.

The layout and the default paths built into `rrd` come from the prefix at configure time. A
build folder that you configure again with another prefix chooses the layout again; a folder that
you set with `-DRR_INSTALL_...DIR` keeps its value. `cmake --install --prefix` with another prefix
installs the configured layout under it, and the install warns.

Sanitizer and thread-sanitizer builds:

```sh
cmake -B build-san -DRR_SANITIZE=ON && cmake --build build-san && ctest --test-dir build-san
cmake -B build-tsan -DCMAKE_C_FLAGS="-fsanitize=thread -g" \
	-DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread" && cmake --build build-tsan
```

## Starting a Ratchet Relay Server

The steps below start a single node. Replace `/opt/ratchet` with your install prefix.

### 1. Install

`cmake --install` makes these files. It never overwrites a file that exists.

- `etc/rr.conf.example`: the sample config, with paths already set to your prefix.
- `etc/keys/kek.bin`: the key-encryption key. It is 32 random bytes with mode 0600.
- `etc/tls/nodes-ca.pem` and `etc/tls/clients-ca.pem`: one CA for nodes and one for clients. The CA
  private keys are in `etc/tls/ca/`. Keep them private, or move them off the host.
- `etc/tls/server.pem` and `server.key`: the certificate of this node.

The `openssl` command must be on the `PATH` at install time. Without it, no keys are made.

### 2. Configure

```sh
cp /opt/ratchet-server/etc/rr.conf.example /opt/ratchet-server/etc/rr.conf
```

Edit `rr.conf`. Every setting has a comment above it. The ones you will usually change:

| Section | Setting | Why |
|---------|---------|-----|
| `[security]` | `admin_principal` | SPIFFE ID of the client that may create topics and set ACLs. Empty means nobody. |
| `[server]` | `listen_addr`, `listen_port` | Where the mTLS listener binds (default `0.0.0.0:7443`). |
| `[server]` | `client_listener` | `true` serves clients on the listener. `false` carries node links only. |
| `[logging]` | `level`, `format` | The sample sets `trace`. Use `info` or `json` . |
| `[security]` | `file_encryption_enabled` | `true` needs `kek_path`. |

A relative path in `rr.conf` resolves against the data directory, not the config folder.

Client certificates: make them with `rr_certgen`, which signs with `etc/tls/ca/clients-ca.key` (see
[Local development](#local-development)). The client identity is the SPIFFE URI SAN of its
certificate. The path `/node/` is reserved for node certificates.

### 3. Run

```sh
/opt/ratchet/bin/rrd --config /opt/ratchet/etc/rr.conf
```

With `--config` alone, the data directory is `data` next to the config folder (`/opt/ratchet/data`).
`rrd` creates it, with the transaction log (`txlog/`), the topic segments and the index folders.

Other ways to start:

```sh
rrd -D /var/lib/ratchet                             # reads /var/lib/ratchet/rr.conf
RRDATA=/var/lib/ratchet rrd                         # same, from the environment
rrd --config /etc/ratchet/rr.conf -D /var/lib/ratchet   # config here, data there
```

Rules at startup:

- The KEK file must be a regular file of exactly 32 bytes with mode 0600 or tighter. If not, `rrd`
  logs the reason and exits with status 1.
- A config error prints `rrd: config error: ...` and exits with status 1. A bad command line exits
  with status 2.

Success looks like `rrd ready` in the log.

To stop `rrd`, send `SIGINT` or `SIGTERM`. It shuts down in steps and exits with status 0. Each step
is logged as a `WARN` line that starts with `shutdown:`, and the last line is `shutdown complete`.
While a step takes long, the log repeats it every 5 seconds. A second signal does not cut the
shutdown short: it logs the current step and the shutdown goes on. `SIGHUP` is ignored.

A `SIGKILL` or a crash is safe too: the next start replays the log from the last checkpoint. The
checkpoint is saved every `checkpoint_interval` with a default of 30 seconds, and at a clean stop.

### 4. Run a three-node cluster

Each node needs its own `rr.conf`, data directory and certificate.

1. Pick a unique `node_id` for each node in `[cluster]`.
2. List the other voting nodes in `peers`, as `id=host:port`. Example for node 1:
   `peers = 2=node2.example.com:7443,3=node3.example.com:7443`.
3. Give each node a certificate from the node CA whose URI SAN is its address:
   `spiffe://example.org/node/node2.example.com:7443`. All nodes must trust the same `peer_tls_ca`.
   `cmake --install` makes one, for `-DRR_KEYS_NODE_HOST` and `-DRR_KEYS_NODE_PORT`
   (default `localhost:7443`). Make the others with `rr_certgen node --host=HOST --port=PORT
   --domain=DOMAIN`.
4. Start all nodes. They elect a leader. A write (publish) sent to a follower gets `REDIRECT` to the leader.

To add a node to a running group, set `non_voting = true` on it. The leader adds it and promotes it
later. A node that joins after the leader deleted old log files cannot catch up yet: the joiner
snapshot is not built.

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
