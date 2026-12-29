# ZenthrilDB Lock Manager Specification

## Scope

The Lock Manager Foundation provides local in-memory coordination for future
transaction isolation, MVCC, page access, and catalog changes.

It does not implement:

- distributed locks
- lock escalation
- intention locks
- predicate locks
- SQL isolation levels

## Lock Modes

| Mode | Meaning |
|---|---|
| `Shared` | multiple transactions may hold the same resource for read-compatible access |
| `Exclusive` | only one transaction may hold the resource |

Compatibility matrix:

| Requested / Existing | Shared | Exclusive |
|---|---:|---:|
| Shared | yes | no |
| Exclusive | no | no |

The same transaction may reacquire a lock it already owns. A transaction may
upgrade its own single shared lock to exclusive when no other transaction holds
the resource.

## Resource Model

`LockResourceId` supports:

- database
- metadata
- table
- page

The lock manager stores resource identifiers independently from storage classes
to keep coupling low.

## API

`LockManager` supports:

- `tryAcquire(transactionId, resource, mode)`
- `acquire(transactionId, resource, mode, timeout)`
- `acquireGuard(transactionId, resource, mode, timeout)`
- `release(transactionId, resource)`
- `releaseAll(transactionId)`
- `holds(transactionId, resource, mode)`
- `activeLockCount()`
- `activeLockCount(resource)`

`LockGuard` is move-only. The manager must outlive all guards. Each
`acquireGuard` adds a scoped owner. Nested guards share one grant and the
strongest acquired mode remains until explicit downgrade or final release.
A pre-existing manual acquisition survives the last scoped release. Direct
construction of a guard adopts an existing manual grant instead and returns
an invalid guard if there is no grant.

Explicit `release`, `releaseAll` and transaction cleanup revoke all guards
for the affected grants. An old guard cannot release a replacement grant.
`valid()` means the handle is attached, not that it has survived revocation.
Use `holds` to check current transaction ownership.

`upgrade` requires an existing grant. It returns false for a non-owner
without queueing and succeeds immediately for the exclusive owner.

## Concurrency Model

All lock table mutations are protected by a mutex. Waiting uses a condition
variable per waiter. Removing an unsuccessful request rechecks the queue
under the same lock. `currentWaiters` counts pending requests only.
Wait-for cycle detection is advisory. Timeouts still bound waiting.

## Security and Race-Condition Requirements

The lock manager must prevent:

- exclusive lock overrun while shared locks are active
- multiple exclusive owners on one resource
- forgotten release through RAII usage
- invalid transaction id acquisition
- indefinite blocking in MVP APIs

## Future Work

- validate wait-for graph accuracy for concurrent conversion and cancellation
- lock conversion queue fairness
- intention lock modes
- page latch integration
- MVCC snapshot integration
