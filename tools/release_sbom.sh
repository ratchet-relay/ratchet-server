#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-only
# Usage: release_sbom.sh <version> <commit> <repo url>
# Prints the SPDX 2.3 JSON SBOM of the source archive of <version> (vX.Y.Z) made from <commit>, in
# the git checkout it runs in. It is written by hand because a scanner finds no package manifest in
# a C tree: the server, the vendored raft (third_party/raft) and the OpenSSL it builds against.
# The creation time is the commit time, so the same commit always gives the same document.
set -u

if [ $# -ne 3 ]; then
	echo "usage: release_sbom.sh <version> <commit> <repo url>" >&2
	exit 2
fi

VERSION=$1
COMMIT=$2
REPO_URL=$3

if ! printf '%s' "$VERSION" | grep -Eq '^v[0-9]+\.[0-9]+\.[0-9]+$'; then
	echo "release_sbom.sh: version must look like v0.1.0, not '$VERSION'" >&2
	exit 2
fi

if ! printf '%s' "$REPO_URL" | grep -Eq '^https://github\.com/[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$'; then
	echo "release_sbom.sh: repo url must look like https://github.com/owner/name, not '$REPO_URL'" >&2
	exit 2
fi

COMMIT=$(git rev-parse --verify "$COMMIT^{commit}") || exit 1
created=$(TZ=UTC git log -1 --format=%cd --date=format-local:%Y-%m-%dT%H:%M:%SZ "$COMMIT") || exit 1
nums=${VERSION#v}
repo=${REPO_URL#https://github.com/}
archive=ratchet-relay-server-$nums.tar.gz

cat << EOF
{
  "spdxVersion": "SPDX-2.3",
  "dataLicense": "CC0-1.0",
  "SPDXID": "SPDXRef-DOCUMENT",
  "name": "$archive",
  "documentNamespace": "$REPO_URL/releases/tag/$VERSION/source-sbom",
  "creationInfo": {
    "created": "$created",
    "creators": ["Organization: ratchet-relay", "Tool: release_sbom.sh"]
  },
  "documentDescribes": ["SPDXRef-Package-server"],
  "packages": [
    {
      "SPDXID": "SPDXRef-Package-server",
      "name": "ratchet-relay-server",
      "versionInfo": "$nums",
      "packageFileName": "$archive",
      "downloadLocation": "$REPO_URL/releases/download/$VERSION/$archive",
      "sourceInfo": "git commit $COMMIT",
      "filesAnalyzed": false,
      "licenseConcluded": "NOASSERTION",
      "licenseDeclared": "AGPL-3.0-only AND Apache-2.0",
      "copyrightText": "NOASSERTION",
      "externalRefs": [
        {
          "referenceCategory": "PACKAGE-MANAGER",
          "referenceType": "purl",
          "referenceLocator": "pkg:github/$repo@$VERSION"
        }
      ]
    },
    {
      "SPDXID": "SPDXRef-Package-raft",
      "name": "raft",
      "versionInfo": "NOASSERTION",
      "downloadLocation": "https://github.com/RedisLabs/raft",
      "sourceInfo": "vendored in third_party/raft, changed by ratchet-relay",
      "filesAnalyzed": false,
      "licenseConcluded": "NOASSERTION",
      "licenseDeclared": "BSD-2-Clause",
      "copyrightText": "Copyright (c) 2013, Willem-Hendrik Thiart"
    },
    {
      "SPDXID": "SPDXRef-Package-openssl",
      "name": "openssl",
      "versionInfo": ">=3.5.0 <4.0.0",
      "downloadLocation": "https://github.com/openssl/openssl",
      "sourceInfo": "not in the archive: linked from the build host",
      "filesAnalyzed": false,
      "licenseConcluded": "NOASSERTION",
      "licenseDeclared": "Apache-2.0",
      "copyrightText": "NOASSERTION"
    }
  ],
  "relationships": [
    {
      "spdxElementId": "SPDXRef-DOCUMENT",
      "relationshipType": "DESCRIBES",
      "relatedSpdxElement": "SPDXRef-Package-server"
    },
    {
      "spdxElementId": "SPDXRef-Package-server",
      "relationshipType": "CONTAINS",
      "relatedSpdxElement": "SPDXRef-Package-raft"
    },
    {
      "spdxElementId": "SPDXRef-Package-server",
      "relationshipType": "DEPENDS_ON",
      "relatedSpdxElement": "SPDXRef-Package-openssl"
    }
  ]
}
EOF
