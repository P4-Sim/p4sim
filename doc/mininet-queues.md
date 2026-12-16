# Queues in Mininet and in P4sim

When a port of a hardware switch is congested, the backlog waits in the output
queues of that port. The port sends one frame after the other at its line rate,
and the scheduler picks the next frame each time. A P4 program that reads
`enq_qdepth`, `deq_qdepth` and `deq_timedelta` sees the whole queue.

BMv2 `simple_switch` in Mininet, the way p4lang/tutorials runs it, does not
work like that ([p4lang/project-ideas#40](https://github.com/p4lang/project-ideas/issues/40)).
Most of the queue builds up in the Linux kernel, where the P4 program does not
see it, and the switch sends in bursts. This page explains why, gives
measurements, says what helps in Mininet, and shows how P4sim models the link
instead.

## Where the packets wait in Mininet

Mininet's `TCLink` limits the data rate of a link with a queueing discipline
(qdisc) on each of its two interfaces. The tutorials give a link a bandwidth in
`topology.json` (the `ecn` exercise: 512 kbit/s between s1 and s2). For a link
of 10 Mbit/s, Mininet runs on each end:

```
tc qdisc add dev s1-eth2 root handle 5:0 htb default 1
tc class add dev s1-eth2 parent 5:0 classid 5:1 htb rate 10Mbit burst 15k
tc qdisc add dev s1-eth2 parent 5:1 handle 10: netem delay 0ms limit 1000
```

`limit` is the link's `max_queue_size`; netem's default is 1000 packets. A frame
that `simple_switch` sends on s1-eth2 passes these stages:

| Stage | Holds | When it is full |
|---|---|---|
| egress queues of simple_switch | 64 packets per port and priority (`set_queue_depth`) | the packet is dropped |
| egress pipeline | | |
| `output_buffer` of simple_switch, after the egress | 128 packets, for all ports | the egress thread waits |
| transmit thread: `pcap_sendpacket()`, a `send()` on a packet socket | the send buffer of the socket, `net.core.wmem_default`: 212,992 bytes, about 92 frames of 1042 bytes | `send()` waits |
| qdisc of s1-eth2: HTB at the link rate, then netem | `limit` packets | the packet is dropped |

simple_switch does not know the rate of the link. It sends as fast as it can,
and the qdisc holds the frames. A frame in the qdisc still counts against the
send buffer of the packet socket. When that buffer is full, `send()` waits.
Then `output_buffer` fills up, then the egress thread waits, and only then do
the egress queues fill up and drop packets. The P4 program sees only this last
part. In the first run of the table below it sees 39 ms of a one-way delay of
211 ms.

The kernel wakes the waiting sender when half of the send buffer is free.
simple_switch then takes about 47 packets from its egress queue within a few
milliseconds and stalls for about 35 ms, while the link delivers one frame every
0.83 ms. These bursts are the jumps of `deq_qdepth` in
[forum thread 1391](https://forum.p4.org/t/1391).

Two other cases:

- If the qdisc `limit` is smaller than the send buffer, for example
  `max_queue_size=10`, the kernel drops packets before the socket buffer fills
  up. The egress queues of simple_switch stay empty: `enq_qdepth` is 0, and the
  `ecn` exercise never marks a packet.
- If more packets arrive than the simple_switch process can forward, the queue
  is in its input buffer, before the pipeline. With 1000-byte packets,
  simple_switch forwarded about 5,800 packets per second (48 Mbit/s) on our
  computer, so a 100 Mbit/s link was never the bottleneck. This rate depends on
  the CPU and on how BMv2 was built.

`simple_switch_grpc` has the same queues and the same transmit path.

## Measurements

The links were set up as above, with network namespaces and veth pairs (Mininet
itself was not used). The switch was `simple_switch` 1.15.8 (image
`p4lang/p4c:1.2.5.19`) on Linux 6.18 (WSL2). The network is h1 → s1 → h2, and
the link s1–h2 is the bottleneck. h1 sends UDP at a constant rate, with
1000-byte payloads, for 3 s. The egress writes `enq_qdepth` and `deq_timedelta`
into the payload, and h2 records the one-way delay. The P4sim runs model the
same network, with output queues of 64 packets as in BMv2. The scripts of these
measurements are not part of P4sim; ask the maintainers if you need them.

| Bottleneck, offered load | Setup | One-way delay (median) | Of it in `deq_timedelta` | Packets with `enq_qdepth >= 10` |
|---|---|---|---|---|
| 10 Mbit/s, 20 Mbit/s | Mininet links | 211 ms | 39 ms (22%) | 100% |
| | Mininet links, `max_queue_size=10` | 9 ms | 0.1 ms (1%) | 0% |
| | no `bw` on the link; `set_queue_rate 1199 2` | 54 ms | 53 ms (99%) | 100% |
| | P4sim | 53.8 ms | 52.9 ms (98%) | 100% |
| | P4sim, `TransferBufferSize=128` | 160.5 ms | 52.9 ms (33%) | 100% |
| 100 Mbit/s, 120 Mbit/s | Mininet links | 197 ms | 0.1 ms (0%) | 8% |
| | no `bw` on the link; `set_queue_rate 11996 2` | 168 ms | 0.0 ms (0%) | 0% |
| | P4sim | 5.4 ms | 5.3 ms (98%) | 100% |

The rest of the P4sim delay is the time the frame takes on the links.
`TransferBufferSize=128` gives each port of P4sim a buffer after the egress, like
the `output_buffer` of simple_switch: the P4 program then sees only a third of
the delay.

## What helps in Mininet

- **Let simple_switch limit the rate.** Remove `bw` from the bottleneck link,
  and set the rate and depth of the egress queue with `simple_switch_CLI`:
  `set_queue_rate <packets per second> <port>` and
  `set_queue_depth <packets> <port>`. The queue then stays in simple_switch,
  where the P4 program sees it (99% in the table). But the rate is in packets
  per second, so it matches the link only for one packet size: 10 Mbit/s with
  1042-byte frames is 1199 packets per second. It also works only while
  simple_switch keeps up with that rate, which it did not at 100 Mbit/s. And the
  timing still depends on the clock and load of the computer.
- **A small `max_queue_size` does not help.** The kernel drops the packets, and
  the queue disappears instead of moving into the switch.
- **In BMv2 itself** (not done): a rate in bits per second for the egress
  queues, or an `output_buffer` that holds only one or two frames per port.
  The timing would still depend on the computer.

## In P4sim

A link of P4sim sends a frame in the time that its size takes at the
`DataRate` of the channel, in simulation time. A port takes its next packet
from the output queues only when it is free
([event-driven-tm-scheduler.md](event-driven-tm-scheduler.md)), and
`TransferBufferSize` is 0 by default. So the whole backlog stays in the output
queues: `enq_qdepth`, `deq_qdepth` and `deq_timedelta` see it, and the
scheduler (strict priority, or one of [switch.md](switch.md#queue-schedulers))
decides the order on the wire. The speed of the computer changes only how long
the simulation takes, not its results.

`p4-bottleneck` shows this on a 100 Mbit/s link between two switches. Each host
sends a bulk flow (120 and 150 Mbit/s) and a small flow in priority 7 to the
other, so the port of each switch onto the link is congested:

```
./ns3 run p4-bottleneck
```

```
host0 -> host1, through port 1 of s0
flow               sent  received    lost   one-way delay (us):     mean        max
small, UDP 5000     999       999    0.0%                       147.77     190.37
bulk,  UDP 6000   14999     10854   27.6%                     11751.23   12044.32
frames over the link: 11726.7 per second; its data rate allows 11726.1
P4 program, queues of port 1 of s0:  queue   packets   time in the queue (us): mean        max   deepest
                                        7       999                          42.63      85.23         0
                                        0     10854                       11645.66   11939.18       127
bulk: mean one-way delay - delay without queueing - time in queue 0 = 1.384 us
...
[PASS] both directions carry the data rate of the link
[PASS] the queueing delay of the bulk flows is the time in queue 0 that the P4 program measured
[PASS] the small flows lost nothing and waited at most for the frames already on the wire
```

Without queueing, a packet takes 104 us from host to host. The link carries one
frame every 85.28 us in each direction: 1054 bytes on the wire and a 12-byte gap
(Ethernet framing). Queue 0 is full (128 packets), and the P4 program measures
the queueing delay of the bulk flow to within 1.4 us. The small flow waits at
most for the frame that is on the wire.

With `--transfer=128`, the small flow waits behind the frames in the buffer
after the egress: its one-way delay is 10.9 ms on average instead of 0.15 ms.
The P4 program then sees only about half of the delay of the bulk flow. `--rate=10Mbps` (with lower
`--bulkRate`, `--reverseBulkRate` and `--smallRate`) runs the same network at
10 Mbit/s.

Other examples with congested ports:

- `p4-latency` splits the one-way delay into its parts; its last run sends
  120 Mbit/s into a 100 Mbit/s port.
- `p4-priority-queues`: strict priority for a small flow.
- `p4-ecn`: the `ecn` exercise of p4lang/tutorials, with its 512 kbit/s link
  ([tutorials.md](tutorials.md)).
- `p4-link-monitoring`: the `link_monitor` exercise.

P4sim counts `deq_timedelta` and `enq_timestamp` in nanoseconds, BMv2 in
microseconds ([switch.md](switch.md#time-and-random-numbers-in-the-p4-program)).
A threshold in time must be scaled when a program moves from one to the other.

These measurements used UDP at constant rates. TCP was not measured
([forum thread 1373](https://forum.p4.org/t/1373) reports TCP in Mininet that
recovers too fast).
