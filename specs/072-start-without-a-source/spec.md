# Spec 072: a node starts without a source that does not attach

- **Status**: implemented (approved by the owner 2026-12-23)
- **Date**: 2026-12-23
- **Author**: Claude, from the load run on hugr-node v0.6.13
- **Amends**: spec 006 (the first failing step stops the bootstrap): not for a source's `ATTACH`

## Problem

In the load run of 2026-12-23 the nodes of the group `users` were killed for memory and one was killed with no grace.
The killed node's connections stayed open at the PostgreSQL server, which had no slot left. Every new node then failed
on one source of about twenty, `bootstrap step "6 profile: source dynsrc3" failed`, and exited. The group served nobody
for the rest of the run, though all the other sources were there.

One database that is down must not stop the nodes that read twenty others. A node that serves already lives with it: its
tick lists the source as pending and tries again. A script that fails after a source has the same rule (spec 047).

## Design

- **At the bootstrap** a source of the profile that does not attach is held: the log says `step 6 profile: source <alias>
  not attached (<class>) - retried by the tick`, the scripts after it do not run, a source that `DEPENDS ON` it is held
  with it, and the node goes on and serves.
- **The tick** tries it again after 10 s, doubling, at most 5 minutes (spec 047's `RETRY`), and runs its scripts once it
  attaches. Until then the heartbeat lists it as pending, class `error`: `it did not attach (<class>)`. It asks for no
  restart and does not hold back the profile's applied version.
- **A statement that reads it** attaches it itself, as a lazy source's reader does (spec 035), so a server that is back
  is read at once. When it does not attach, the statement is refused: `acl: a source this statement reads could not be
  attached (<class>)`, without the source's name. A source that fails on a serving node's tick is read the same way.
- **Waiting for a dead server.** Statements wait for one attach of a source at a time. Those that waited for an attach
  that failed get its answer instead of one more attempt each. The start script sets `PGCONNECT_TIMEOUT` to 10 s unless
  the environment has it: libpq would wait as long as TCP does, and the sources attach one after another.

Only a source's `ATTACH` changes. The policy catalog, tresor, the profile's extensions and settings, and a script with
`ON ERROR FAIL NODE` stop the bootstrap as before. A script after the sources that reads a held source fails, and its own
`ON ERROR` decides.

## Security

The log and the heartbeat carry the error's class, never its text: a source's error may hold its connection string. The
bootstrap's failure used to print that text. A principal is not told the source's name.

## Tests

`test/e2e/bootstrap/run.sh`: two sources of the profile are away while node b starts. It serves and reports both; a read
of one is refused while another statement answers; once they are back, a statement attaches the first and the tick the
second.

## Alternatives

- **A mark per source, required or not.** Nobody asked for a required source; `ON ERROR FAIL NODE` on a script says it.
- **Retrying inside the bootstrap.** The node would serve nobody while it waits for one database.
