# Network IQ for research workers

Use Network IQ to process a pair of synchronized complex streams without an RF retransmission. The receiver feeds the existing capture buffers. The downstream radar, recording, display and federation code stays in the worker. Direct SDR capture and replay remain available. A sender cannot change the worker's tuner, rate or configuration.

## Build and run locally

Start from a configured VectorWarp source tree with its ordinary build dependencies and API dependencies. Add the ZeroMQ 4.3 or newer development package with its pkg-config file. The full Linux and macOS build scripts enable Network IQ. For direct CMake builds, turn on the option shown below. The research launcher below uses a source checkout with its binaries in `bin/`.

```sh
cmake -S . -B build/research -DBLAH2_ENABLE_NETWORKIQ=ON -DBUILD_TESTING=OFF
cmake --build build/research --target blah2 blah2-iq-send
bin/blah2 --receiver-status
node api/config-generate.js NetworkIQ > station.yml
node script/network-iq-worker.cjs station.yml station-a /tmp/worker-a 25400
```

Use your normal toolchain and receiver options with the CMake command (for example, add `-DBLAH2_ENABLE_RSPDUO=OFF` or `-DBLAH2_LOCAL_BUILD_RSPDUO=ON` if SDRplay Hardware API 3.15 is not installed locally). The receiver status must show NetworkIQ as compiled and loadable. The worker reads a site configuration, creates a **new** private directory and launches a loopback API and processor. Do not reuse an existing directory. It keeps site and processing settings, reassigns application ports consecutively from the given port, redirects recordings and evidence paths, disables truth feeds, track forwarding, manifold recording, automatic clips, cutouts and automatic cleanup, and sets an independent node ID and registry. Use absolute paths for input calibration and cue files. Review the generated configuration before using custom paths. Keep enough free space for manual recordings. Use an independent port range and log file for each process.

Open the worker at [127.0.0.1 on port 25400](http://127.0.0.1:25400). From a second terminal with GNU Radio 3.10 and gr-zeromq, run the paired test source against the generated 2 MS/s profile.

```sh
python3 examples/gnuradio-iq.py --rate 2000000 --port 5555 --seconds 30
```

Set the site's actual frequency and output sample rate before starting a physical source. A wideband profile needs a matching channelizer and lane plan. Increasing only the input sample rate can exceed the correlation length limit.

## Choose the input in Setup

In a build with Network IQ enabled, open Settings and start or review setup. Select **Receiver**, choose **Network IQ**, and enter the endpoint. The wizard shows the matching GNU Radio connection address or VectorWarp sender instructions. Use **Save step & Continue** to store the receiver, then enter the output frequency and sample rate. The final review shows the saved endpoint.

A fresh, unconfigured installation can preselect a single detected local receiver (such as a B210). You can change it before saving. Once you select Network IQ, the setup assistant ignores stale discovery results. A later receiver scan may still list the B210, and switching to it requires an explicit selection. Leave the radio under GNU Radio's control while using this input.

## Set up GNU Radio Companion

Experimental PlutoSDR support works through this GNU Radio Network IQ path (using a dual-RX synchronized two-channel flowgraph such as a software-unlocked 2-RX ADALM-Pluto or 2-RX Pluto+/AD9361 setup with a shared clock/LO and matched channel rates matching `capture.fs`).

1. Supply synchronized reference and surveillance streams in physical order. Apply DC correction or filters upstream. Match both signal paths in delay, output rate and frequency translation. Preserve complex samples.
2. On each stream use **Stream to Vector**, complex, length 4,096. Connect the reference to input 0 and surveillance to input 1 of **Streams to Vector**, two inputs, each with vector length 4,096. Check the worker's antenna assignments and automatic input role settings.
3. Connect a **ZMQ PUSH Sink**, complex, vector length 8,192, address `tcp://127.0.0.1:5555`, bind off, tags off, HWM 8. Start the VectorWarp receiver first. A clocked SDR supplies pacing. The example uses a throttle for its synthetic signal.
4. In VectorWarp choose **Network IQ**. Set `capture.device.endpoint` to `gnuradio://127.0.0.1:5555`. Confirm the sample rate and frequency after DSP. Use one sender per socket.

A raw vector is 4,096 complex values from input 0 followed by 4,096 from input 1. One message may hold up to 16 complete vectors. For producers that interleave individual complex samples use `pairs://127.0.0.1:5555` and a complex PUSH vector length of two. Both formats use little-endian complex float32. A matching byte count cannot identify swapped channels, wrong vector organization, hidden upstream drops or unequal filter delays. Verify a distinct test pattern on both channels before relying on results.

### Channel roles and timing

Network IQ carries no receiver gain settings. Unequal hardware or digital gain can change which input automatic selection chooses for each illuminator. For reproducible comparisons, set `input_role_mode: manual` and specify the physical channels for each illuminator on **both** inputs being compared. For example, if input 0 is the reference, set `reference_channel: 0` and `surveillance_channels: [1]`. With automatic roles, check the startup log for each lane. A line with `gain_normalized=0` means the selector compares uncorrected levels.

### Automatic startup

Start VectorWarp first and run the flowgraph normally. There is no delay block to add. On each connection, raw `gnuradio://` and `pairs://` inputs drain packets until two consecutive half-second windows are within 5% of the configured rate. Expect about a second of startup data to be skipped, or longer for bursty input. Radar processing and recording start with a fresh pair of channels. Settings shows the measured rate and the cumulative number of sample pairs skipped during warmup. If the rate warning persists, check the sample rate after decimation and the link capacity. File sources need real-time pacing. VWIQ1 uses its own sample counters and bypasses this step.

If UHD still reports a startup overflow on a B210, GNU Radio can optionally schedule its first sample after tuning, just before the flowgraph starts.

```python
source.set_start_time(uhd.time_spec(source.get_time_now().get_real_secs() + 0.75))
graph.start()
```

The 750 ms lead is a one-time wait before sampling. Leave ADS-B timing unchanged. Check the sender's UHD overflow reports and receive time tags during capture. VectorWarp cannot detect all upstream drops. Raw IQ carries no RF time tags. The processor estimates the interval midpoint from host time and local backlog, so DSP group delay, queued data and network transit can shift it. Match both channels and measure end-to-end timing for your flowgraph before using ADS-B for evaluation. The isolated research launcher disables truth feeds.

## Move acquisition to another computer

On the acquisition host, forward a loopback port over an authenticated connection to the processing host. Substitute the actual login and host.

```sh
ssh -N -o ExitOnForwardFailure=yes -L 127.0.0.1:5555:127.0.0.1:5555 user@processor
```

Use the same GNU Radio graph, or set the worker endpoint to `vwiq://127.0.0.1:5555/station-a` for the acquisition-only sender. Build the sender with the USRP module for a live B210. Use a **separate** ordinary two-channel USRP configuration on the acquisition host. The sender owns that SDR exclusively. Do not open a radio already owned by a running processor.

```sh
bin/blah2-iq-send usrp.yml vwiq://127.0.0.1:5555/station-a
```

The sender uses the site's existing capture settings. Turning on `capture.replay.state` in its configuration selects the recording reader and paced playback instead. A looping playback advances the source epoch. Live USRP mode requires a qualified hardware sample clock. A backpressure timeout stops the sender. Check the link, then restart the sender. No control messages are accepted over the IQ socket.

The VWIQ1 wire format uses one little-endian 88-byte header defined by [NetworkFrame.h](../src/capture/NetworkFrame.h) and two equal planar complex float32 channels. It carries a station identifier, stream, epoch, first sample, device epoch tick, rate, frequency, count and a hardware-continuity flag. Station names contain 1–31 lowercase ASCII letters, digits, hyphens or underscores. The receiver checks the declared station, rate, frequency, flags and payload bounds. The station name is a routing check. Use a trusted host and an authenticated tunnel for remote access. A device sample counter gives relative time only.

## Run another site independently

For a five-channel Kraken use the existing HeIMDALL V2 receiver. Configure its data host as `127.0.0.1` with a distinct forwarded port. Keep gain control at the acquisition site. From the processor, forward the data port to the acquisition host. Use an available stream, since a live service may already have a consumer.

```sh
ssh -N -o ExitOnForwardFailure=yes -L 127.0.0.1:24504:127.0.0.1:8091 user@kraken-host
# In a second terminal, use the Kraken site's own geometry, frequency and calibration.
node script/network-iq-worker.cjs kraken-site.yml station-b /tmp/worker-b 25500
```

Add each worker's loopback API port to a separate [read-only coordinator](node-federation.md). Check the node IDs, site coordinates and lane frequencies on discovery. Each worker keeps an independent sample clock, queue, processing history and recording directory. This topology does not phase-align separate stations. Run a single worker first, then both, and stop one sender to check that the other continues processing.

## Limits and recovery

Two complex float32 channels require 16 bytes per sample pair. At 30.72 MS/s this is 491.52 MB/s or 3.932 Gb/s before transport overhead. Five unsigned 8-bit complex channels at 2.4 MS/s need 24 MB/s or 192 Mb/s before framing. Measure the entire path with the actual tunnel and CPU load. Use local processing if a link cannot keep up. Decimation changes the usable RF bandwidth and requires a suitable anti-alias filter and new lane plan.

Settings shows the measured arrival rate over roughly two seconds and warns above a 5% deviation. It reports buffered duration at the last append, discontinuities, known missing pairs, local discards, invalid messages and resumes. Raw GNU Radio streams have unverified source time. Loss counts only include locally observable events and explicit framed gaps. A stall over two seconds, disconnect, invalid input or overflow retires paired buffers. A changed stream or source epoch also starts a fresh processing interval. An affected recording is interrupted. Review recording errors and preserve complete files and sidecars together. Network recordings can be replayed but cannot qualify as exact RF acquisition.

Stop the sender, worker and tunnel with Ctrl-C. The source launcher does not install or restart services. Restore native ownership of any radio you moved, then verify advancing input, new processed intervals, receiver health and the original backend at that site. This experimental path has no release or hardware qualification.
