# Known limitations

This file lists limits of the server that are known and accepted for now: what happens, who is
affected, and what to do about it. Each entry says whether a fix is planned.

Limits that come from a standard's own limits (name lengths, nesting depth and so on) are not
listed here. They are in the design file of their subsystem and in the error that refuses the
input.

## Expiring certificates: last seen is the last handshake

The list of expiring client certificates (`rr_acl list-expiring`) knows a certificate only from
the TLS handshakes where a client used it. A connection that stays open is not seen again until
it reconnects, because TLS 1.3 has no renegotiation and an established connection is not closed
when its certificate expires.

What can happen: an instance keeps one connection open for days with an old certificate. Its row
can leave the list while the instance still uses it:

- after 2 days without a handshake, when the same principal (or, for an intermediate CA, the
  same subject) has connected with a newer certificate, a later not-after, in the meantime;
- after 90 days without a handshake in any case.

The instance then fails at its next connect once the old certificate has expired, and the list
gave no warning for it.

Who is affected: services that keep connections open for days and renew their certificate in
place without reconnecting.

What to do: reconnect after a certificate renewal (most clients that reload their certificate do
this), or keep certificate lifetimes well above the longest connection lifetime.

Planned: a node re-records the certificates of its live client connections once a day. Not
scheduled yet.
