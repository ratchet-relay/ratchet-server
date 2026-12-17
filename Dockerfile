# SPDX-License-Identifier: AGPL-3.0-only

# Production image of rrd and its admin tools. Config, TLS files and the KEK are mounted at run
# time: the image holds no keys (RR_INSTALL_KEYS=OFF). Debian trixie ships OpenSSL 3.5.

ARG DEBIAN_IMAGE=debian:trixie-slim

FROM ${DEBIAN_IMAGE} AS build

RUN apt-get update \
	&& apt-get install -y --no-install-recommends \
		build-essential cmake ninja-build libssl-dev openssl ca-certificates \
	&& rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY . .

# image.yml sets release for a version tag; any other build has the stage of its branch.
ARG RR_VERSION_STAGE=

# Programs go under /usr (/bin and /lib are symlinks in Debian); config, data, log and pid folders
# are absolute, which wins over the prefix.
RUN cmake -B /build -G Ninja \
		-DCMAKE_BUILD_TYPE=Release \
		-DCMAKE_INSTALL_PREFIX=/usr \
		-DRR_INSTALL_SYSCONFDIR=/etc/ratchet \
		-DRR_INSTALL_DATADIR=/var/lib/ratchet \
		-DRR_INSTALL_LOGDIR=/var/log/ratchet \
		-DRR_INSTALL_RUNDIR=/var/run/ratchet \
		-DRR_INSTALL_EXTDIR=lib/ratchet/extensions \
		-DRR_INSTALL_KEYS=OFF \
		-DRR_BUILD_TESTS=OFF \
		-DRR_TEST_HOOKS=OFF \
		${RR_VERSION_STAGE:+-DRR_VERSION_STAGE=$RR_VERSION_STAGE} \
	&& cmake --build /build \
	&& cmake --install /build --strip

# The image config logs info to stderr for Docker and has no pid file; mount your own over it.
RUN sed -e 's|^file = .*/rrd\.log$|file = stderr|' -e 's|^pid_file = .*|pid_file =|' \
		-e 's|^level = .*|level = info|' /etc/ratchet/rr.conf.example > /etc/ratchet/rr.conf \
	&& grep -q '^file = stderr$' /etc/ratchet/rr.conf \
	&& grep -q '^pid_file =$' /etc/ratchet/rr.conf \
	&& [ "$(grep -c '^level = ' /etc/ratchet/rr.conf)" = 1 ] \
	&& grep -q '^level = info$' /etc/ratchet/rr.conf


FROM ${DEBIAN_IMAGE}

ARG RR_UID=10001
ARG RR_GID=10001

# openssl and bash: rr_certgen calls them.
RUN apt-get update \
	&& apt-get install -y --no-install-recommends libssl3t64 openssl ca-certificates bash \
	&& rm -rf /var/lib/apt/lists/* \
	&& groupadd --system --gid "${RR_GID}" ratchet \
	&& useradd --system --uid "${RR_UID}" --gid ratchet --home-dir /var/lib/ratchet \
		--no-create-home --shell /usr/sbin/nologin ratchet

COPY --from=build /usr/bin/rrd /usr/bin/rr_* /usr/bin/
COPY --from=build /usr/lib/librr_client.so* /usr/lib/librr_protobuf.so* /usr/lib/
COPY --from=build /usr/lib/ratchet/ /usr/lib/ratchet/
COPY --from=build /usr/share/doc/ratchet/ /usr/share/doc/ratchet/
COPY --from=build /etc/ratchet/ /etc/ratchet/

RUN mkdir -p /etc/ratchet/tls /etc/ratchet/keys /var/lib/ratchet /var/log/ratchet \
		/var/run/ratchet \
	&& chown ratchet:ratchet /var/lib/ratchet /var/log/ratchet /var/run/ratchet \
		/etc/ratchet/tls /etc/ratchet/keys \
	&& chmod 0700 /etc/ratchet/keys /var/lib/ratchet

USER ratchet:ratchet
WORKDIR /var/lib/ratchet
VOLUME ["/var/lib/ratchet"]
EXPOSE 7443

# Arguments given to docker run replace CMD, so a config or data directory elsewhere needs no
# --entrypoint.
ENTRYPOINT ["rrd"]
CMD ["--config=/etc/ratchet/rr.conf", "-D", "/var/lib/ratchet"]
