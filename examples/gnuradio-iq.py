#!/usr/bin/env python3
"""Send paced, distinct filtered channels to a local Network IQ receiver for a rate test."""
import argparse
import signal
import threading
from gnuradio import blocks, filter, gr, zeromq

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--rate", type=int, default=2000000, help="complex samples per second per channel")
parser.add_argument("--port", type=int, default=5555)
parser.add_argument("--seconds", type=float, default=30)
args = parser.parse_args()
if not 100000 <= args.rate <= 61440000 or not 1024 <= args.port <= 65535 or not 0 < args.seconds <= 3600:
    parser.error("check rate, port and duration")

done = threading.Event()
for sig in (signal.SIGINT, signal.SIGTERM):
    signal.signal(sig, lambda *_: done.set())
graph = gr.top_block()
length = 4096
mux = blocks.streams_to_vector(gr.sizeof_gr_complex * length, 2)
for channel, period in enumerate((65521, 65519)):
    source = [complex(-0.25, i / 65536) if channel else complex(i / 65536, -0.5) for i in range(period)]
    graph.connect(blocks.vector_source_c(source, True),
                  filter.fir_filter_ccf(1, [1 / 64] * 64),
                  blocks.stream_to_vector(gr.sizeof_gr_complex, length), (mux, channel))
# Omit the throttle for SDR sources paced by a hardware clock.
graph.connect(mux, blocks.throttle(gr.sizeof_gr_complex * 2 * length, args.rate / length),
              zeromq.push_sink(gr.sizeof_gr_complex, 2 * length, f"tcp://127.0.0.1:{args.port}",
                               100, False, 8, False))
graph.start()
try:
    done.wait(args.seconds)
finally:
    graph.stop()
    graph.wait()
