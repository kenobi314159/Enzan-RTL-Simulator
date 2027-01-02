# `src/ipc` — the kernel/GUI protocol

The wire format and the transport that carry a simulation between the headless kernel and the
graphical front end.

## Why there is a protocol at all

The kernel and the GUI are **separate processes**, and they must not be collapsed into one for
convenience. The reasons are concrete: the kernel must be testable and scriptable with no display
attached, a stalled or slow GUI must never stall the kernel, and attaching a local GUI to a kernel
on a remote compute server is something users of commercial tools do daily. Everything in this
directory exists to serve those three, and a change that makes any of them harder is a change in the
wrong direction.

## Responsibility

- **The wire format** (`Codec.h`) — framing, the little-endian primitives, and the bounds
  checking that turns a corrupt or mismatched stream into a protocol error rather than an
  allocation the machine cannot satisfy.
- **The messages** (`Protocol.h`) — every request and event, with one `serialize` function each.
- **The transport** (`Transport.h`) — the listening Unix domain socket, the connection, and the
  buffering in both directions.
- **The kernel end** (`KernelServer.h`) — the session that owns a kernel, a live waveform
  database and the recorder filling it, and answers a client's requests about them.

## Allowed dependencies

This directory builds **two** libraries, and the split is the point rather than a build detail.

`enzan::ipc` — the protocol and the transport — depends on `common` and `eir` and nothing else. Both
ends of a connection link it, and the GUI has no business linking the simulation kernel: the
separation of the two is only real if they can be built apart. Values cross the socket as
`eir::BitVector`, in the same two-plane layout the state arena uses, so a value is copied rather
than converted. A VHDL signal's are sent as the bits its codes stand for, as every waveform shows
them, and so its width is given as that too: a client told the width of the codes would hold a trace
that none of the values sent for it fits. A value a client deposits or forces comes the same way,
and the session stores the codes it stands for.

`enzan::ipc_server` — the kernel end — depends on `ipc`, `runtime`, `wavedb` and `elab`, because
by its nature it owns a kernel and a waveform database. Only the `enzan` executable links it.

## Design notes

**One `serialize` per message, shared by both directions.** The writer and the reader present
the same member functions, so encoding and decoding a message are the same function read twice.
An encoder and a decoder written separately drift, and a field added to one and forgotten in the
other is a defect that only shows up when the two ends are different builds — which is precisely
the case a remote attach creates.

**Version mismatch is refused, never negotiated.** `ProtocolVersion` is compared in the handshake
and a difference ends the connection with a message saying so. A GUI and a kernel that
half-understand each other would display wrong values, and correctness comes before convenience.

**Message numbers are permanent**, for the same reason diagnostic codes are: a peer built against an
older header decodes by number. Requests are numbered from 1 and events from 128, so a message
travelling in the wrong direction is visible in a trace instead of being silently misread.

**Everything read off the socket is untrusted**, even from a friendly peer, because a half-written
frame or a version skew produces plausible-looking nonsense. Lengths are capped, counts are
checked against the bytes actually remaining before anything is resized, and a decode failure is
sticky so that a caller never receives a half-filled message that looks usable. A payload with
trailing bytes is a failure too: it means the two ends disagree about the message.

**The client pulls values; the kernel never pushes one.** While a run goes the kernel says how far
it has got (Progress), and the client asks for the changes it lacks of the signals it shows
(FetchChanges), and asks again only once the answer has come. So one answer at most is on its way,
an answer is bounded in bytes, and what a client has not taken yet waits in the kernel's database,
which spills to disk past its budget, rather than in a queue on the socket that grows for as long
as the client lags. A client asks by change number, not by time, because a signal can change twice
at one time and a range of times would repeat or lose one of the two. The changes are the
database's, recorded per settled time slot: a GUI shown delta-level intermediate values would draw
transitions that no waveform file contains.

**An answer carries two arrays a signal, not a list of changes.** The times and the values are each
one block, which both ends copy whole. A run can make millions of changes a second, and a change
that was an object of its own, with an allocation for its value, cost more to carry than to
simulate.

**Nothing blocks.** A blocking write is precisely how a slow GUI stalls a kernel: a client that
stops reading fills the socket buffer and the kernel sits in `write` until it comes back. Output
is queued in the connection and drained whenever the socket will take it, so a client that stops
reading costs the kernel memory and nothing else. Writes use `MSG_NOSIGNAL` for the same reason
— a peer that vanishes must make the write fail, not raise `SIGPIPE` and take the simulation
with it.

**A stale socket path is reused; a live one is not.** A path left behind by a kernel that was
killed has to be reusable or the user is stranded, and a path a running kernel is serving must
not be unlinked or the next kernel silently steals the session. The two look identical on disk,
so the listener tells them apart by trying to connect.

**A shown signal is recorded.** Subscribing tells the kernel which signals the client shows, and
the kernel records each from then on whatever its logging scope, so that everything the client
fetches is in the database. A signal in scope has been recorded all along, so one added to the wave
window mid-run brings its past with it.

## The kernel end

**A run is interrupted, not chopped up.** `KernelServer` calls the kernel's `run` once for the
whole span the client asked for and answers its interrupt poll from inside it, servicing the
socket between time slots. Slicing the run into short fixed spans would have been simpler and
wrong: responsiveness would depend on how much simulated time the client happened to ask for, and
the kernel's progress would depend on the client's.

**The poll is throttled, not answered at every slot.** A design with many short time slots would
otherwise spend a system call on each one. A hundredth of a second is far below what anyone can
perceive in a Stop button and far above the cost of asking. Output that is waiting is the exception
and is offered to the socket every millisecond: an answer is far larger than the socket's buffer, and
one buffer a hundredth of a second would leave the window ever further behind the run.

**A stop is latched.** Clearing it when a run *starts* rather than when one is *asked for* would
drop a stop that arrived in the gap between the two, and the kernel would run on after the user
had pressed the button.

**The last slot of a run is flushed before the client is told the run is over.** A slot is
normally written when the next one begins, which is right for a file and wrong at a pause: the
last thing the design did would be missing until it was told to carry on, which looks exactly
like the simulator having lost an event.

**One client at a time.** A second attach is refused with a message rather than queued. Two
clients would need the kernel to serve two logging scopes and two subscription sets over one run,
and nothing asks for that yet.

**A client leaving is not an error.** A kernel with a socket to listen on carries on simulating and
waits for the next one, which is what detaching means; a kernel that was handed its client directly
has nowhere for another to come from and stops for that reason alone.
