# Raspberry Pi 4 guide

> **Archived — no longer supported:** Raspberry Pi is no longer a supported
> VectorWarp platform. This guide is retained for historical reference only;
> see [Install VectorWarp](INSTALL.md) for currently supported Linux
> (x86-64 / ARM64) and macOS (Apple Silicon) systems.

The historical Pi profile was a **Raspberry Pi 4B with 8 GB RAM** running
**Raspberry Pi OS Lite 64-bit Bookworm**. Use a 32 GB microSD card initially.
The Bookworm Lite preview is available through its
[Imager manifest](https://github.com/mickeyslaven/blah2-VectorWarp/releases/download/v0.1.10-pi4-preview/vectorwarp-pi4-0.1.10.rpi-imager-manifest)
and [release page](https://github.com/mickeyslaven/blah2-VectorWarp/releases/tag/v0.1.10-pi4-preview).
Its internal software checks passed, but fresh-card boot and Wi-Fi qualification
are pending. Pi 5 is future work.

## Flash and first boot the preview

1. Install Raspberry Pi Imager, download and open the versioned
   [`vectorwarp-pi4-0.1.10.rpi-imager-manifest`](https://github.com/mickeyslaven/blah2-VectorWarp/releases/download/v0.1.10-pi4-preview/vectorwarp-pi4-0.1.10.rpi-imager-manifest),
   and choose the Pi 4 Bookworm Lite image. The manifest is required for Imager
   customization; selecting only the bare `.img.xz` does not provide the
   headless Wi-Fi, login, and SSH flow.
2. In Imager customization, set hostname, locale/time zone, a username with a
   password or SSH key, and enable SSH. For Wi-Fi, also set the network name,
   password, and country. Ethernet can omit Wi-Fi. The image contains no factory
   login or preconfigured network.
3. Write the card, boot the Pi, and connect over SSH or open
   `http://<hostname>.local:3000/` from a device on the same network. Use the
   DHCP address if mDNS is unavailable. For an RSPduo, obtain, install, and
   accept [SDRplay Hardware API 3.15 for Linux ARM64](SDRPLAY_SETUP.md) yourself,
   then choose
   **Install SDRplay support** in Settings and wait for the local build.
   VectorWarp does not distribute SDRplay software.
4. Choose the receiver in Settings and review the neutral 100 MHz frequency and
   zero-valued site placeholders. For an RSPduo, complete the vendor API and
   **Install SDRplay support** step first. Then select **Save & Restart** to start
   processing.

The image profile prepares the tested Pi 4B 8 GB RSPduo geometry: 2 MS/s,
500 ms CPI, ±300 Hz (301×411), tracking, and Automatic acceleration. It starts
with radar stopped. Its automatic sample-counter policy selects ratio three only
when SDRplay reports the qualified dual-tuner 6 MHz ADC / 2 MS/s geometry. Other
RSPduo modes automatically retain ratio one, and status/recording provenance
shows both the `auto` policy and effective ratio. Other receiver profiles ignore
those RSPduo-specific flags.

## Updating a preview image

The preview image does not preconfigure the stable VectorWarp APT repository.
For application updates, use the [installation page](https://mickeyslaven.github.io/blah2-VectorWarp/#install)
to configure the signed Bookworm repository, then update with APT. You can instead
obtain a matching stable Bookworm ARM64 DEB and install that exact file:

```sh
sudo apt install ./vectorwarp_X.Y.Z-1_debian12_arm64.deb
```

Use a release-supplied `vectorwarp_<version>-1_debian12_arm64.deb`; do not use
a Debian 13/Trixie package. This command updates VectorWarp while resolving its
dependencies from Raspberry Pi OS and preserves the image's Pi 4 RSPduo
performance drop-in. Continue normal OS maintenance separately:

```sh
sudo apt update && sudo apt full-upgrade
```

After configuring the stable Bookworm repository, update with:

```sh
sudo apt update && sudo apt install vectorwarp
```

## Advanced: source installation on Bookworm

1. In Raspberry Pi Imager, select **Raspberry Pi OS Lite (64-bit) Bookworm**.
   Before writing the card, set the hostname, locale/time zone, Wi-Fi name,
   password and country, a username with password or SSH key, and enable SSH.
   Write the card, boot the Pi, then connect by SSH. The downloadable preview
   image is the preferred Pi 4 route; this source path is an advanced alternative.
2. Install the Linux build prerequisites in the
   [source-install guide](INSTALL.md#1-install-linux-build-dependencies), including
   a supported patched Node.js release (`22.23.4+`, `24.22.1+`, or `26.12.1+`) at `/usr/bin/node`. For the Vulkan candidate, also install
   the guide's Vulkan and glslang development packages.
3. Clone, preflight, build, and install. `--jobs 1` is accepted by
   `build-native.sh` and reduces peak build memory on the Pi; remove it only if
   the Pi has sufficient memory and cooling for more parallel work.

   ```sh
   git clone https://github.com/mickeyslaven/blah2-VectorWarp.git
   cd blah2-VectorWarp
   script/build-native.sh --preflight --backend all --gpu auto --jobs 1
   script/build-native.sh --backend all --gpu auto --jobs 1
   sudo script/install-native.sh --preflight
   sudo script/install-native.sh
   ```

   `--backend all` builds Kraken, USRP, HackRF, and Network IQ support plus the
   local RSPduo source kit. `--gpu auto` is the build default and includes Vulkan
   when its dependencies are usable. The installer preserves existing
   `/etc/vectorwarp/config.yml` and does not start VectorWarp.
4. Check the GPU driver with
   `/opt/vectorwarp/libexec/vectorwarp-gpu-setup --status`. If it reports a
   missing driver, run
   `sudo /opt/vectorwarp/libexec/vectorwarp-gpu-setup --install-driver` and review
   the distribution's Mesa transaction. If service-account access is missing,
   run the helper's `--enable-service-access` action with `sudo`.
5. Run `vectorwarp` over SSH. It starts only the web API when needed and prints
   its address. From another device on the same network, open
   `http://<pi-address>:3000/`; do not use `localhost` from that other device.
   Keep this unauthenticated UI on a trusted LAN/VPN or behind an authenticated
   gateway.
6. For an RSPduo, install and accept SDRplay's vendor Hardware API yourself.
   VectorWarp does not distribute it. In Settings, select **RSPduo**, use
   **Install SDRplay support**, wait for the local adapter build to complete, then
   configure the receiver and choose **Save & Restart**. See
   [SDRplay setup](SDRPLAY_SETUP.md) for the vendor/API service details.

## Tested RSPduo configuration

Select RSPduo in Settings to generate its acquisition settings from the shared
[canonical configuration](../config/config.yml). For a reviewable YAML document,
run `node api/config-generate.js RspDuo` from the source or installed application
directory. The generator writes to stdout and does not change the active config.
Retain your receiver serial, network, recording and site values. To reproduce
the earlier Pi workload below, choose one surveillance worker and four FFT
threads, and adapt its 551 MHz transmitter to your actual installation.

Use two RSPduo channels at **2 MS/s**, **551 MHz**, and **500 ms CPI** (one
million samples). Enable clutter, detection, and tracking; use one surveillance
path and no array reference. Set clutter lags **-10…399** (410 taps; the YAML
upper bound is exclusive, so use `delayMax: 400`), delay map **-10…400** (411 bins),
and Doppler map **±300 Hz** (301 rows). These settings describe an earlier tested
workload, not qualification of the current unified artifact or a general
real-time promise. FFT geometry follows the same processing implementation used
on other platforms.

Set **Settings → Radar → Processing → Processing hardware** to **Automatic**. Pi follows the
same runtime capability and correctness checks as other platforms. Geometry and
actual device features determine supported acceleration; the Pi model or receiver
name does not select different DSP, detection, temporal integration or tracking.

### Apply the tested service environment

The image already includes the Pi 4 RSPduo performance drop-in and its stock
BCM2711 performance-governor unit. A matching-DEB update preserves that image
configuration. The following opt-in commands apply only to a source install or
an existing operating-system installation being configured for this exact
dual-RSPduo profile; run them before choosing **Save & Restart**:

```sh
sudo install -d /etc/systemd/system/vectorwarp-processor.service.d
sudo install -m 0644 contrib/systemd/pi4-rspduo-performance.conf \
  /etc/systemd/system/vectorwarp-processor.service.d/pi4-rspduo-performance.conf
sudo systemctl daemon-reload
```

The drop-in enables the bounded paired CPI queue and bulk USB transport, uses
measured FFT plans and two clutter CPU slots, and limits BLAS/OpenMP to one
thread. Its automatic sample-counter policy applies ratio three only for the
tested dual-tuner 6 MHz ADC / 2 MS/s output mode and falls back to ratio one for
other RSPduo modes. These settings apply on the next processor
start. An already-running processor needs `vectorwarp restart` after saving
the configuration. Remove this drop-in and reload systemd to return to the
normal service environment.

The short comparisons also used a stock 1.8 GHz Pi 4 CPU with the performance
governor and cooling that avoided throttling. The drop-in does not change the
OS governor or clocks. Faster startup is not promised: measured FFT planning
and AUTO's accuracy comparisons happen before steady operation.

## Check that it is running

After **Save & Restart**, confirm fresh receiver and processor status in
Settings, then use:

```sh
vectorwarp status
vectorwarp logs
```

Successful portable-stage qualification reports `vulkan`; CPU is also a valid
AUTO outcome when a GPU is unavailable or fails correctness or runtime-health
checks. Driver discovery alone is not qualification. Confirm fresh frame-bound
execution receipts, map updates and active detection/tracking before treating
the setup as successful. For a driver diagnostic, run
`/opt/vectorwarp/libexec/vectorwarp-gpu-setup --status`.

## Evidence and limits

An earlier Pi 4 profile completed live Automatic-mode processing with zero
drops, faults, or final complete-CPI backlog. This historical result does not
qualify the current unified artifact. Revalidate its runtime receipts and live
timing after changing receiver, CPI, range, Doppler settings or software.

## Unified AUTO processing

Pi used the common `Acceleration` stage selection and the shared downstream
detector, temporal integration and tracker contract. Portable, wideband, and
unified GPU-resident Vulkan stages all run with zero `shaderFloat64`
requirement (the resident backend uses FP32 + 48-bit float-float emulated
precision `ff_*`), though Raspberry Pi itself is archived and no longer a
supported platform. Correctness-qualified stages may remain
selected even when slower than the CPU baseline, subject to runtime-health guards.

The earlier Pi-specific `vulkan+cpu` worker used frozen DSP code. It is no longer
a production build target, is rejected by packaging and installation, and is
never selected by the processor. Its obsolete source fixtures have been removed;
old measurements remain historical evidence only. Use the common
[GPU qualification and capability receipts](GPU_ACCELERATION.md) for current
acceptance; no new Pi hardware result is claimed by this source change.

Image maintainers can use the [Pi image packaging guide](PI_IMAGE_PACKAGING.md).
