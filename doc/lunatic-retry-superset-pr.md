# Fix retry admission and class-bound handling in Lunatic HN-F

## Defect 1: fresh requests could block the credit needed to release them

When retry-source tracking was exhausted, a fresh first attempt could remain at the head of the request queue indefinitely:

1. An earlier request received `RetryAck` and later obtained a protocol credit. The associated reservation prevented new first attempts from allocating its transaction resource.
2. A newer first attempt therefore needed a `RetryAck`, but no retry-source entry was available to record its source and credit type.
3. The fresh request remained at the queue head without being admitted or receiving `RetryAck`.
4. The earlier requester’s credited resend or `PCrdReturn` was queued behind the fresh request and could not reach the logic that releases the retry-source entry.

This formed a closed dependency cycle: the fresh request waited for the source entry, while the operation that would release that entry waited behind the fresh request. The cycle persisted even with all response channels continuously serviced.

A single additional ingress slot was insufficient because a serial, non-reorderable sender could keep the credit-consuming request behind another refused first attempt.

This behavior contradicts the purpose of the CHI retry mechanism: a request reaching the Completer must be admitted or receive `RetryAck` so that the REQ channel is not blocked. It also prevents the guaranteed progress of an already credited second attempt.

## Fixing semantics

### Deferred first attempts

When the oldest first attempt cannot acquire retry-source tracking and a delivered protocol grant exists, the Home can move ready first attempts into a separate FIFO instead of leaving them at the ingress head.

Deferred requests:

- Own no transaction tracker, retry-source entry, or protocol-credit reservation.
- Preserve first-attempt order.
- Remain subject to the normal admission, ordering, class, event, and credit checks.
- Are included in reset, drain, invariant, and protocol-activity accounting.
- Have bounded storage of 1,024 entries per requester, corresponding to the CHI outstanding-transaction bound rather than an arbitrary ingress expansion.

The ordinary ingress limit remains strict. Deferred storage does not authorize additional link-credit advertisement and does not merge protocol-credit accounting with link-credit accounting.

### Credit-release bypass

While an oldest deferred request cannot obtain retry-source tracking, the admission logic can select:

- A compatible credited resend.
- A valid `PCrdReturn`.
- A no-response `PrefetchTgt`, where applicable.

These requests bypass deferred first attempts without bypassing their own validation. Consuming the resend or returned credit then releases the retry-source entry and any associated reservation, allowing deferred requests to receive `RetryAck` or be admitted.

The existing guarantee that a resource is reserved before `PCrdGrant` is preserved. Deferred or newer first attempts cannot steal that reservation.

### Configurable admission policies

Two first-attempt policies are provided through `strategy.retry.mode`:

- **Buffered:** admission follows the previous resource-availability behavior, with deferred-first-attempt handling used when retry-source tracking is exhausted. This remains the default and the Type 3 behavior.
- **Immediate:** a first attempt is also retried when it is not below its dedicated allocation and an outstanding, ungranted retry obligation can accept a static reservation under the configured class maximum. Type 7 selects this behavior.

Already granted or canceled obligations do not trigger immediate priority. Requests below their dedicated allocation retain the exception and may still allocate.

Immediate mode does not remove the deferred fallback. It therefore supports configurations beyond the reference requester envelope instead of recreating the same cycle when source tracking becomes full.

Deferred capacity is configured through `structure.retry.deferred`. When requester retry is enabled and retry-source storage is finite, the capacity must be exactly 1,024 so every legal requester outstanding sequence has a bounded escape path. Unlimited retry-source tracking permits a smaller value, including zero, because that form of source exhaustion cannot occur.

## Defect 2: immediate priority could access outside the class arrays

The new immediate-priority predicate initially evaluated the retry tier using an unchecked class index.

Two inputs could produce an invalid index:

- A classes-disabled first attempt carrying a four-bit `PCrdType` greater than three.
- A classes-enabled request whose QoS was not covered by any configured class range, causing class lookup to return the array size.

Evaluating the retry tier with those values could read beyond the four class arrays, resulting in undefined behavior before existing class handling ran.

## Fixing semantics

The class-array bound is now checked before evaluating the retry tier. C++ short-circuit evaluation prevents an invalid class index from reaching the array lookup.

Valid-class admission behavior is unchanged. Existing handling of malformed field values is otherwise unchanged; the fix only prevents out-of-bounds access and preserves model invariants and reset containment.

## Progress guarantees and boundaries

Under fair external progress, every outstanding retry obligation has a path to one of these outcomes:

- Admission of its credited resend.
- Cancellation and release through `PCrdReturn`.
- Retention as a recorded obligation until the required resource becomes available.

The fix does not guarantee progress when a sink permanently withholds responses or when a requester never offers its credited resend or credit return. A protocol credit also does not bypass REQ-channel head-of-line blocking at the sender: it guarantees static allocation only after the credited flit reaches the Home.
