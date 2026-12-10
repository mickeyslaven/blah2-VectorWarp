'use strict';
const {test} = require('node:test');
const assert = require('node:assert/strict');
const {verifyBundledLocalOwner, checkReceiverStartWithLocalReadiness} = require('./receiver-start-check');
const {timingBytes, validateTiming} = require('./heimdall-timing');

test('local processor cannot adopt an unrelated or failed Heimdall service', () => {
  const config = {capture: {device: {heimdall: {host: '127.0.0.1', port: 5000, control_port: 8092}}}};
  const ready = {pid: 42, status: 'ready', bindHost: '127.0.0.1', dataPort: 5000, controlPort: 8092};
  const options = {read: () => JSON.stringify(ready), execute: (_exe, args) => args[0] === 'show' ? '42' : ''};
  verifyBundledLocalOwner(config, options);
  ready.pid = 43;
  assert.throws(() => verifyBundledLocalOwner(config, options), err => {
    assert.match(err.message, /not owned/);
    assert.equal(err.code, 'KRAKEN_LOCAL_SERVICE_NOT_READY');
    return true;
  });
  assert.throws(() => verifyBundledLocalOwner(config, {...options, execute: () => {throw Error('inactive');}}), err => {
    assert.match(err.message, /inactive/);
    assert.equal(err.code, 'KRAKEN_LOCAL_SERVICE_NOT_READY');
    return true;
  });
  assert.throws(() => verifyBundledLocalOwner(config, {
    ...options,
    read: () => { const err = new Error('ENOENT'); err.code = 'ENOENT'; throw err; }
  }), err => err.code === 'KRAKEN_LOCAL_SERVICE_NOT_READY');
  verifyBundledLocalOwner({capture: {device: {heimdall: {host: '192.0.2.10'}}}},
    {read: () => assert.fail(), execute: () => assert.fail()});
});

test('local Kraken readiness retries transient KRAKEN_LOCAL_SERVICE_NOT_READY until Heimdall is ready', async () => {
  const priorService = process.env.VECTORWARP_LINUX_SERVICE;
  process.env.VECTORWARP_LINUX_SERVICE = '1';
  try {
    const config = {capture: {device: {heimdall: {host: '127.0.0.1', port: 5000, control_port: 8092}}}};
    let ownerChecks = 0;
    let waits = 0;
    const result = await checkReceiverStartWithLocalReadiness('/inert/config.yml', {
      attempts: 5,
      wait: async ms => { assert.equal(ms, 1000); waits += 1; },
      check: async () => {
        ownerChecks += 1;
        if (ownerChecks < 3) {
          verifyBundledLocalOwner(config, {
            read: () => assert.fail('must not read ready.json while inactive'),
            execute: () => { throw new Error('inactive'); }
          });
        }
        verifyBundledLocalOwner(config, {
          read: () => JSON.stringify({pid: 99, status: 'ready', bindHost: '127.0.0.1', dataPort: 5000, controlPort: 8092}),
          execute: (_exe, args) => args[0] === 'show' ? '99' : ''
        });
        return {state: 'upstream-verified'};
      }
    });
    assert.deepEqual(result, {state: 'upstream-verified'});
    assert.equal(ownerChecks, 3);
    assert.equal(waits, 2);

    await assert.rejects(checkReceiverStartWithLocalReadiness('/inert/config.yml', {
      attempts: 2,
      wait: async () => {},
      check: async () => verifyBundledLocalOwner(config, {
        read: () => JSON.stringify({pid: 99, status: 'pending', bindHost: '127.0.0.1', dataPort: 5000, controlPort: 8092}),
        execute: (_exe, args) => args[0] === 'show' ? '99' : ''
      })
    }), err => err.code === 'KRAKEN_LOCAL_SERVICE_NOT_READY' && /not owned/.test(err.message));
  } finally {
    if (priorService === undefined) delete process.env.VECTORWARP_LINUX_SERVICE;
    else process.env.VECTORWARP_LINUX_SERVICE = priorService;
  }
});

test('timed readers reject unknown versions and invalid anchor ranges', () => {
  assert.equal(timingBytes(0x4d434851), 0);
  const packet = Buffer.alloc(32 + 8 + 96);
  packet.writeUInt32BE(0x4d434854, 0); packet.writeUInt32BE(8, 8);
  packet.writeUInt32BE(1, 40); packet.writeUInt32BE(96, 44);
  packet.writeBigUInt64BE(8n, 128);
  validateTiming(packet, 1);
  packet.writeUInt32BE(2, 40);
  assert.throws(() => validateTiming(packet, 1), /Unsupported/);
  packet.writeUInt32BE(1, 40); packet.writeBigUInt64BE(7n, 128);
  assert.throws(() => validateTiming(packet, 1), /Unsupported/);
});
