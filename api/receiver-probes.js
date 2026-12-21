'use strict';

// Observation only. Never open an SDR, install a package, or change a service.
const fs = require('fs').promises;
const path = require('path');
const {execFile} = require('child_process');
const {getUpstreamStatus} = require('./upstream-status');

const SERVICE_UNITS = Object.freeze({
  'kraken-suite-v2': ['vectorwarp-heimdall.service', 'krakensdr-suite-v2.service', 'heimdall-v2.service'],
  'sdrplay-api': ['vectorwarp-sdrplay.service', 'sdrplay.service', 'sdrplay_apiService.service']
});
const COMMANDS = Object.freeze({
  libraries: ['/usr/sbin/ldconfig', '/sbin/ldconfig'],
  service: ['/usr/bin/systemctl', '/bin/systemctl'],
  receiverStatus: [process.env.BLAH2_RECEIVER_STATUS_EXECUTABLE || path.resolve(__dirname, '../bin/blah2')]
});

async function smallFile(file, limit = 1024) {
  let handle;
  try {
    handle = await fs.open(file, 'r');
    const buffer = Buffer.alloc(limit + 1);
    const {bytesRead} = await handle.read(buffer, 0, buffer.length, 0);
    if (bytesRead > limit) throw new Error('Receiver metadata exceeds its size limit.');
    return buffer.subarray(0, bytesRead).toString('utf8').trim();
  } catch (error) {
    if (error.code === 'ENOENT' || error.code === 'ENOTDIR') return null;
    throw error;
  } finally {
    if (handle) await handle.close();
  }
}

function runCommand(file, args, {signal, timeoutMs = 1500, env} = {}) {
  return new Promise((resolve, reject) => {
    execFile(file, args, {
      signal, timeout: Math.min(timeoutMs, 3000), maxBuffer: 262144,
      encoding: 'utf8', windowsHide: true, cwd: '/',
      env: {PATH: '/usr/sbin:/usr/bin:/sbin:/bin', LANG: 'C', LC_ALL: 'C', ...(env || {})}
    }, (error, stdout) => {
      if (error) {
        // Do not relay command output or paths into the browser error message.
        const failure = new Error('The read-only receiver software check failed.');
        failure.code = error.code;
        reject(failure);
      } else resolve(stdout);
    });
  });
}

function darwinReceiverStatusEnv(source = process.env) {
  const allowed = ['VECTORWARP_MACOS_STATE', 'HOME', 'BLAH2_SDRPLAY_INCLUDE_DIR', 'BLAH2_SDRPLAY_LIBRARY', 'UHD_IMAGES_DIR'];
  const result = {};
  for (const key of allowed) {
    if (typeof source[key] === 'string' && source[key].length) result[key] = source[key];
  }
  return result;
}

function dependenciesFromCache(cache) {
  if (typeof cache !== 'string' || Buffer.byteLength(cache) > 262144)
    throw new Error('Invalid runtime-library inventory.');
  const result = {
    Kraken: {state: 'unknown'}, Cr8: {state: 'unknown'}, RspDuo: {state: 'unknown'},
    Usrp: {state: 'unknown'}, HackRF: {state: 'unknown'}
  };
  // The linker cache proves presence, not successful hardware initialization.
  if (/^\s*libdlcr\.so(?:\.[\d.]+)?\s/m.test(cache))
    result.Cr8 = {state: 'installed'};
  if (/^\s*libhackrf\.so(?:\.[\d.]+)?\s/m.test(cache))
    result.HackRF = {state: 'installed'};
  const sdrplay = /^\s*libsdrplay_api\.so\.(3\.15(?:\.\d+)?)\s/m.exec(cache);
  if (sdrplay) result.RspDuo = {state: 'installed', version: sdrplay[1]};
  const uhd = [...cache.matchAll(/^\s*libuhd\.so\.(\d+)\.(\d+)([.\d]*)\s/gm)]
    .find(match => Number(match[1]) > 4 || (Number(match[1]) === 4 && Number(match[2]) >= 1));
  if (uhd) result.Usrp = {state: 'installed', version: `${uhd[1]}.${uhd[2]}${uhd[3]}`};
  // An absent cache entry is not proof of absence: SDKs can use private RPATHs.
  return result;
}

function serviceFromProperties(properties) {
  if (typeof properties !== 'string' || properties.length > 65536)
    throw new Error('Invalid service observation.');
  const sections = properties.trim().split(/\n\s*\n/);
  const loaded = sections.filter(section => /^LoadState=loaded$/m.test(section));
  if (loaded.some(section => /^ActiveState=active$/m.test(section))) return {state: 'running'};
  if (loaded.length) return {state: 'stopped'};
  return {state: 'unknown'};
}

function receiverStatusFromJson(text) {
  if (typeof text !== 'string' || Buffer.byteLength(text) > 262144)
    throw new Error('Invalid receiver capability report.');
  let report;
  try { report = JSON.parse(text); }
  catch (_) { throw new Error('Invalid receiver capability report.'); }
  const required = ['Kraken', 'RspDuo', 'Usrp', 'HackRF'];
  const allowed = new Set([...required, 'Cr8', 'NetworkIQ']);
  if (!report || typeof report !== 'object' || Array.isArray(report) ||
      Object.keys(report).some(key => !['schema', 'hardwareProbed', 'receivers'].includes(key)) || report.schema !== 1 ||
      !Array.isArray(report.receivers) || report.receivers.length < required.length ||
      report.receivers.length > allowed.size ||
      report.hardwareProbed !== false)
    throw new Error('Invalid receiver capability report.');
  const receivers = {};
  for (const item of report.receivers) {
    if (!item || typeof item !== 'object' || Array.isArray(item) ||
        Object.keys(item).some(key => !['receiver', 'builtIn', 'compiled', 'moduleLoadable', 'localBuildable', 'error'].includes(key)) ||
        !allowed.has(item.receiver) || receivers[item.receiver] ||
        typeof item.builtIn !== 'boolean' || typeof item.compiled !== 'boolean' ||
        typeof item.moduleLoadable !== 'boolean' ||
        (item.localBuildable !== undefined && typeof item.localBuildable !== 'boolean') ||
        typeof item.error !== 'string' ||
        item.error.length > 240 || /[\u0000-\u001f\u007f]/.test(item.error) ||
        (!item.compiled && item.moduleLoadable))
      throw new Error('Invalid receiver capability report.');
    receivers[item.receiver] = {builtIn: item.builtIn, compiled: item.compiled,
      moduleLoadable: item.moduleLoadable, localBuildable: item.localBuildable === true,
      error: item.error};
  }
  if (!required.every(type => Object.hasOwn(receivers, type)))
    throw new Error('Invalid receiver capability report.');
  return receivers;
}

function createReceiverProbes(config, options = {}) {
  const snapshot = JSON.parse(JSON.stringify(config));
  const platform = options.platform || process.platform;
  const mac = platform === 'darwin' ? require('./macos-receiver-probes').createMacReceiverProbes(options) : null;
  // Options are dependency injection for tests, never request parameters.
  const read = options.readFile || smallFile;
  const list = options.readdir || (directory => fs.readdir(directory));
  const run = options.run || runCommand;
  const upstream = options.upstream || getUpstreamStatus;
  const receiverStatus = options.receiverStatus || (async context =>
    receiverStatusFromJson(await command('receiverStatus', ['--receiver-status'],
      platform === 'darwin' ? {...context, env: darwinReceiverStatusEnv(options.env || process.env)} : context)));
  const readable = options.readable || (async file => {
    try { await fs.access(file, require('fs').constants.R_OK); return true; }
    catch (_) { return false; }
  });
  const exists = options.exists || (async file => {
    try { await fs.access(file, require('fs').constants.X_OK); return true; }
    catch (_) { return false; }
  });

  async function command(kind, args, context) {
    for (const file of COMMANDS[kind]) {
      if (await exists(file)) return run(file, args, context);
    }
    throw new Error('The host does not provide this read-only receiver check.');
  }

  return {
    async usbInventory(_request, {signal} = {}) {
      if (mac) return mac.usbInventory(_request, {signal});
      const directory = '/sys/bus/usb/devices';
      const names = await list(directory);
      if (!Array.isArray(names) || names.length > 512)
        throw new Error('USB inventory exceeds its device limit.');
      const devices = [];
      for (const name of names) {
        if (signal?.aborted) throw new Error('Receiver discovery was cancelled.');
        if (typeof name !== 'string' || !/^[A-Za-z0-9_.+-]+$/.test(name) || name === '.' || name === '..') continue;
        const base = path.join(directory, name);
        let product = await read(path.join(base, 'product'));
        let manufacturer = product ? await read(path.join(base, 'manufacturer')) : null;
        if (!product || !/hackrf|rspduo|usrp/i.test(product)) {
          const vendorId = await read(path.join(base, 'idVendor'));
          const productId = await read(path.join(base, 'idProduct'));
          if (vendorId?.toLowerCase() === '2500' && productId?.toLowerCase() === '0020') {
            manufacturer = manufacturer || 'Ettus Research LLC';
            product = product ? `${product} (USRP B210 bootloader)` : 'USRP B210 bootloader';
          }
        }
        if (!product) continue;
        const serial = await read(path.join(base, 'serial'));
        devices.push({manufacturer, product, serial});
        if (devices.length > 64) throw new Error('USB inventory exceeds its device limit.');
      }
      return devices;
    },
    async dependencyInventory(_request, context) {
      if (mac) return mac.dependencyInventory(_request, context);
      const deps = dependenciesFromCache(await command('libraries', ['-p'], context));
      // Fedora/RHEL commonly exclude /usr/local/lib from ld.so.conf, where the
      // official SDRplay installer places libsdrplay_api.so.3.15.
      if (deps.RspDuo.state !== 'installed' &&
          await readable('/usr/local/lib/libsdrplay_api.so.3.15') &&
          await readable('/usr/local/include/sdrplay_api.h')) {
        deps.RspDuo = {state: 'installed', version: '3.15'};
      }
      return deps;
    },
    async nativeReceiverStatus(_request, context) {
      return receiverStatus(context);
    },
    async serviceStatus({serviceId}, context) {
      const units = SERVICE_UNITS[serviceId];
      if (!units) throw new Error('Unknown receiver service.');
      if (mac) return {state: 'unknown'}; // Vendor services remain independently managed.
      // `systemctl show unit-a unit-b` can exit nonzero when one alias is not
      // installed, even if another alias is active. Observe aliases separately
      // so an absent historical name cannot conceal a running enrolled service.
      const observations = [];
      for (const unit of units) {
        try {
          observations.push(await command('service',
            ['show', '--no-pager', '--property=LoadState', '--property=ActiveState', '--', unit], context));
        } catch (_) {
          // An unavailable alias provides no service-state evidence. If every
          // alias fails, preserve the manager's conservative unknown result.
        }
      }
      if (!observations.length)
        throw new Error('The read-only receiver service check failed.');
      return serviceFromProperties(observations.join('\n\n'));
    },
    async configuredUpstreamStatus(endpoint, context) {
      const saved = snapshot.capture?.device?.heimdall;
      if (!saved || endpoint.host !== saved.host || endpoint.dataPort !== saved.port ||
          endpoint.controlPort !== (saved.control_port ?? 8092))
        throw new Error('Receiver endpoint changed; reload receiver setup.');
      const observed = await upstream(snapshot, {timeoutMs: context?.timeoutMs});
      return {
        available: observed.available === true,
        ...(typeof observed.matched === 'boolean' ? {matched: observed.matched} : {}),
        // No unverified runtime setters are advertised by this status adapter.
        capabilities: [],
        ...(observed.message ? {message: observed.message.slice(0, 160)} : {})
      };
    }
  };
}

module.exports = {createReceiverProbes, dependenciesFromCache, serviceFromProperties,
  receiverStatusFromJson};
