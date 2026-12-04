'use strict';

const assert = require('assert');
const net = require('net');
const {createKrakenControlClient, createReceiverSynchronizer,
  receiverAcceptanceBoundary, requiresReceiverSynchronization} = require('./receiver-sync');

function config(port, overrides = {}) {
  const value = {
    capture: {
      fs: 2400000,
      fc: 204640000,
      replay: {state: false},
      device: {
        type: 'Kraken', channel_count: 5,
        heimdall: {host: '127.0.0.1', port: port + 1, control_port: port},
        reference_channel: 0, surveillance_channels: [1, 2, 3, 4]
      }
    },
    process: {reference_synthesis: {mode: 'dedicated', channels: [0]}}
  };
  Object.assign(value.capture, overrides.capture || {});
  if (overrides.device) Object.assign(value.capture.device, overrides.device);
  return value;
}

function status(state) {
  return {settings: {center_freq: state.frequency, sample_rate: state.sampleRate,
    ...(state.noGain ? {} : {gain: state.gain ?? 20})}, num_channels: state.channels, max_elements: state.maximum,
  reconfiguring: state.reconfiguring, recovering: state.recovering || false,
  operating_mode: state.mode || 'coherent', cooldown_active: false,
  ...(state.channelGains ? {channel_gains: [...state.channelGains]} : {})};
}

async function simulatedSuite(initial, onCommand) {
  const commands = [];
  const sockets = new Set();
  const server = net.createServer(socket => {
    sockets.add(socket);
    socket.setNoDelay(true);
    socket.setEncoding('utf8');
    socket.write(`${JSON.stringify(status(initial))}\n`);
    let buffer = '';
    socket.on('data', chunk => {
      buffer += chunk;
      const lines = buffer.split('\n');
      buffer = lines.pop();
      for (const line of lines) {
        if (!line) continue;
        const command = JSON.parse(line);
        commands.push(command);
        onCommand(command, socket, initial);
      }
    });
    socket.on('close', () => sockets.delete(socket));
  });
  await new Promise((resolve, reject) => {
    server.once('error', reject);
    server.listen(0, '127.0.0.1', resolve);
  });
  return {
    port: server.address().port,
    commands,
    async close() {
      for (const socket of sockets) socket.destroy();
      await new Promise(resolve => server.close(resolve));
    }
  };
}

async function oneShotSuite(onConnect) {
  const sockets = new Set();
  const server = net.createServer(socket => {
    sockets.add(socket);
    socket.on('close', () => sockets.delete(socket));
    onConnect(socket);
  });
  await new Promise((resolve, reject) => {
    server.once('error', reject);
    server.listen(0, '127.0.0.1', resolve);
  });
  return {port: server.address().port, async close() {
    for (const socket of sockets) socket.destroy();
    await new Promise(resolve => server.close(resolve));
  }};
}

async function rejected(promise, code, pattern) {
  try { await promise; }
  catch (error) {
    assert.equal(error.code, code);
    assert.match(error.message, pattern);
    return error;
  }
  assert.fail(`Expected ${code}`);
}

(async () => {
  // Mirror the real C++ Suite's std::stof -> std::to_string(float) ACK, not
  // an idealized JavaScript echo. Every supported tenth-dB value is exercised.
  let roundedAcks = 0;
  const gainMatrix = await simulatedSuite({frequency: 204640000, sampleRate: 2400000,
    channels: 5, maximum: 5, reconfiguring: false, gain: -1}, (command, socket, live) => {
    assert.equal(command.command, 'set_gain');
    const encoded = Number(Math.fround(command.gain).toFixed(6));
    if (encoded !== command.gain) roundedAcks++;
    socket.write(`${JSON.stringify({status: 'success', gain: encoded})}\n`);
    live.gain = command.gain;
    socket.write(`${JSON.stringify(status(live))}\n`);
  });
  try {
    for (let tenth = 0; tenth <= 500; tenth++) {
      const gain = tenth / 10;
      const candidate = config(gainMatrix.port);
      candidate.capture.device.heimdall.gain = gain;
      const accepted = await createKrakenControlClient({statusTimeoutMs: 1000,
        readbackTimeoutMs: 1000}).synchronize(candidate);
      assert.equal(accepted.after.gain, gain);
      assert.deepEqual(accepted.operations.map(item => [item.operation, item.acknowledged, item.readbackMatched]),
        [['set_gain', true, true]], `Gain ${gain} requires its ACK and exact subsequent status`);
    }
    assert.equal(gainMatrix.commands.length, 501);
    assert.equal(roundedAcks, 208);
  } finally { await gainMatrix.close(); }
  const channelGainSuite = await simulatedSuite({frequency: 204640000, sampleRate: 2400000,
    channels: 5, maximum: 5, reconfiguring: false, gain: 18,
    channelGains: [19.7, 19.7, 19.7, 19.7, 19.7]}, (command, socket, live) => {
    assert.equal(command.command, 'set_channel_gains');
    assert.deepEqual(command.gains, [19.7, 25.4, 22.9, 25.4, 22.9]);
    socket.write(`${JSON.stringify({status: 'success', channel_gains: command.gains})}\n`);
    live.channelGains = [...command.gains];
    socket.write(`${JSON.stringify(status(live))}\n`);
  });
  try {
    const candidate = config(channelGainSuite.port);
    candidate.capture.device.heimdall.gain = 18;
    candidate.capture.device.heimdall.channel_gains = [19.7, 25.4, 22.9, 25.4, 22.9];
    const accepted = await createKrakenControlClient({statusTimeoutMs: 1000,
      readbackTimeoutMs: 1000}).synchronize(candidate);
    assert.deepEqual(accepted.after.channelGains, candidate.capture.device.heimdall.channel_gains);
    assert.deepEqual(accepted.operations.map(item => item.operation), ['set_channel_gains']);
  } finally { await channelGainSuite.close(); }
  const commonThenChannelSuite = await simulatedSuite({frequency: 204640000,
    sampleRate: 2400000, channels: 5, maximum: 5, reconfiguring: false, gain: 6,
    channelGains: [7.7, 7.7, 7.7, 7.7, 7.7]}, (command, socket, live) => {
    if (command.command === 'set_gain') {
      socket.write(`${JSON.stringify({status: 'success', gain: command.gain})}\n`);
      live.gain = command.gain;
      live.channelGains = [2.7, 2.7, 2.7, 2.7, 2.7];
    } else {
      assert.equal(command.command, 'set_channel_gains');
      socket.write(`${JSON.stringify({status: 'success', channel_gains: command.gains})}\n`);
      live.channelGains = [...command.gains];
    }
    socket.write(`${JSON.stringify(status(live))}\n`);
  });
  try {
    const candidate = config(commonThenChannelSuite.port);
    candidate.capture.device.heimdall.gain = 2;
    candidate.capture.device.heimdall.channel_gains = [19.7, 25.4, 20.7, 25.4, 22.9];
    const accepted = await createKrakenControlClient({statusTimeoutMs: 1000,
      readbackTimeoutMs: 1000}).synchronize(candidate);
    assert.deepEqual(accepted.operations.map(item => item.operation),
      ['set_gain', 'set_channel_gains']);
    assert.deepEqual(accepted.after.channelGains,
      candidate.capture.device.heimdall.channel_gains);
  } finally { await commonThenChannelSuite.close(); }
  const noChannelGainSuite = await simulatedSuite({frequency: 204640000, sampleRate: 2400000,
    channels: 5, maximum: 5, reconfiguring: false, gain: 18}, () => assert.fail('no command expected'));
  try {
    const candidate = config(noChannelGainSuite.port);
    candidate.capture.device.heimdall.gain = 18;
    candidate.capture.device.heimdall.channel_gains = [19.7, 25.4, 22.9, 25.4, 22.9];
    await rejected(createKrakenControlClient({statusTimeoutMs: 1000,
      readbackTimeoutMs: 1000}).synchronize(candidate),
    'KRAKEN_CHANNEL_GAINS_NOT_REPORTED', /does not support/);
  } finally { await noChannelGainSuite.close(); }
  const impreciseStatus = await simulatedSuite({frequency: 204640000, sampleRate: 2400000,
    channels: 5, maximum: 5, reconfiguring: false, gain: 20}, (command, socket, live) => {
    const encoded = Number(Math.fround(command.gain).toFixed(6));
    socket.write(`${JSON.stringify({status: 'success', gain: encoded})}\n`);
    live.gain = encoded; // ACK encoding is not an exact applied-value receipt.
    socket.write(`${JSON.stringify(status(live))}\n`);
  });
  try {
    const candidate = config(impreciseStatus.port);
    candidate.capture.device.heimdall.gain = 49.6;
    await rejected(createKrakenControlClient({statusTimeoutMs: 200, readbackTimeoutMs: 60})
      .synchronize(candidate), 'KRAKEN_READBACK_TIMEOUT', /did not confirm/);
  } finally { await impreciseStatus.close(); }
  const state = {frequency: 100000000, sampleRate: 2400000,
    channels: 5, maximum: 8, reconfiguring: false};
  const suite = await simulatedSuite(state, (command, socket, live) => {
    if (command.command === 'set_frequency') {
      // An unsolicited old status may race the command response. It must not
      // be mistaken for acknowledgement or readback.
      socket.write(`${JSON.stringify(status(live))}\n`);
      socket.write(`${JSON.stringify({status: 'success', frequency: command.frequency})}\n`);
      live.frequency = command.frequency;
      socket.write(`${JSON.stringify(status(live))}\n`);
    } else if (command.command === 'set_num_elements') {
      socket.write(`${JSON.stringify({status: 'success',
        num_elements: command.num_elements,
        message: 'reconfiguration started (devices reopen + full recalibration)'})}\n`);
      live.reconfiguring = true;
      socket.write(`${JSON.stringify(status(live))}\n`);
      setTimeout(() => {
        live.channels = command.num_elements;
        live.reconfiguring = false;
        socket.write(`${JSON.stringify(status(live))}\n`);
      }, 10);
    } else if (command.command === 'set_gain') {
      socket.write(`${JSON.stringify({status: 'success', gain: command.gain})}\n`);
      live.gain = command.gain;
      socket.write(`${JSON.stringify(status(live))}\n`);
    }
  });
  try {
    const candidate = config(suite.port, {capture: {fc: 204640000},
      device: {channel_count: 3, surveillance_channels: [1, 2]}});
    const result = await createKrakenControlClient({statusTimeoutMs: 300,
      readbackTimeoutMs: 300}).synchronize(candidate);
    assert.equal(result.status, 'synchronized');
    assert.deepEqual(suite.commands, [
      {command: 'set_frequency', frequency: 204640000},
      {command: 'set_num_elements', num_elements: 3}
    ]);
    assert.deepEqual(result.operations.map(item => [item.operation,
      item.acknowledged, item.readbackMatched]), [
      ['set_frequency', true, true], ['set_num_elements', true, true]
    ]);
    const gainConfig = config(suite.port, {device: {heimdall: {host: '127.0.0.1',
      port: suite.port + 1, control_port: suite.port, gain: 12.5}}});
    const gainResult = await createKrakenControlClient().synchronize(gainConfig);
    assert.ok(gainResult.operations.some(item => item.operation === 'set_gain' && item.readbackMatched));
    state.noGain = true;
    const keepResult = await createKrakenControlClient().synchronize(config(suite.port));
    assert.equal(keepResult.status, 'already-matched', 'keep/absence does not require a gain status field');
    await rejected(createKrakenControlClient().synchronize(gainConfig), 'KRAKEN_GAIN_NOT_REPORTED', /did not report gain/);
    state.noGain = false;
    assert.equal(result.after.centerFrequency, 204640000);
    assert.equal(result.after.channelCount, 3);
    assert.equal(result.channelIdentity.hardwareSerialsVerified, false);
    assert.equal(result.hardwareVerified, false);
  } finally { await suite.close(); }

  const refusalState = {frequency: 100000000, sampleRate: 2400000,
    channels: 5, maximum: 5, reconfiguring: false};
  const refusal = await simulatedSuite(refusalState, (command, socket) => {
    socket.write(`${JSON.stringify({status: 'error', message: 'tuner rejected request'})}\n`);
  });
  try {
    const error = await rejected(createKrakenControlClient({statusTimeoutMs: 200,
      readbackTimeoutMs: 200}).synchronize(config(refusal.port, {
      capture: {fc: 101000000}})), 'KRAKEN_COMMAND_REJECTED', /tuner rejected/);
    assert.equal(error.receiverSync.status, 'failed');
    assert.equal(error.receiverSync.operations[0].acknowledged, false);
  } finally { await refusal.close(); }

  const wrongAckState = {frequency: 100000000, sampleRate: 2400000,
    channels: 5, maximum: 5, reconfiguring: false};
  const wrongAck = await simulatedSuite(wrongAckState, (_command, socket) => {
    socket.write(`${JSON.stringify({status: 'success', frequency: 99999999})}\n`);
  });
  try {
    const error = await rejected(createKrakenControlClient({statusTimeoutMs: 100,
      readbackTimeoutMs: 100}).synchronize(config(wrongAck.port,
      {capture: {fc: 101000000}})), 'KRAKEN_ACKNOWLEDGEMENT_MISMATCH',
    /confirmed an unexpected/);
    assert.equal(error.receiverSync.status, 'indeterminate');
    assert.equal(error.receiverSync.operations[0].commandOutcome, 'unknown');
  } finally { await wrongAck.close(); }

  const wrongGainAck = await simulatedSuite({frequency: 204640000, sampleRate: 2400000,
    channels: 5, maximum: 5, reconfiguring: false}, (_command, socket) => {
    socket.write(`${JSON.stringify({status: 'success', gain: 9.9})}\n`);
  });
  try {
    await rejected(createKrakenControlClient({statusTimeoutMs: 100, readbackTimeoutMs: 100}).synchronize(
      config(wrongGainAck.port, {device: {heimdall: {host: '127.0.0.1', port: wrongGainAck.port + 1,
        control_port: wrongGainAck.port, gain: 10}}})), 'KRAKEN_ACKNOWLEDGEMENT_MISMATCH', /confirmed an unexpected/);
  } finally { await wrongGainAck.close(); }

  const noReadbackState = {frequency: 100000000, sampleRate: 2400000,
    channels: 5, maximum: 5, reconfiguring: false};
  const noReadback = await simulatedSuite(noReadbackState, (command, socket) => {
    socket.write(`${JSON.stringify({status: 'success', frequency: command.frequency})}\n`);
  });
  try {
    const error = await rejected(createKrakenControlClient({statusTimeoutMs: 100,
      readbackTimeoutMs: 60}).synchronize(config(noReadback.port, {
      capture: {fc: 102000000}})), 'KRAKEN_READBACK_TIMEOUT', /did not confirm/);
    assert.equal(error.receiverSync.status, 'partial');
    assert.equal(error.receiverSync.operations[0].acknowledged, true);
    assert.equal(error.receiverSync.operations[0].readbackMatched, false);
  } finally { await noReadback.close(); }

  const gainNoReadback = await simulatedSuite({frequency: 204640000, sampleRate: 2400000,
    channels: 5, maximum: 5, reconfiguring: false}, (command, socket) => {
    socket.write(`${JSON.stringify({status: 'success', gain: command.gain})}\n`);
  });
  try {
    await rejected(createKrakenControlClient({statusTimeoutMs: 100, readbackTimeoutMs: 60}).synchronize(
      config(gainNoReadback.port, {device: {heimdall: {host: '127.0.0.1', port: gainNoReadback.port + 1,
        control_port: gainNoReadback.port, gain: 0}}})), 'KRAKEN_READBACK_TIMEOUT', /did not confirm/);
  } finally { await gainNoReadback.close(); }

  const staleAcrossState = {frequency: 100000000, sampleRate: 2400000,
    channels: 5, maximum: 8, reconfiguring: false};
  const staleAcrossOperations = await simulatedSuite(staleAcrossState,
    (command, socket, live) => {
      if (command.command === 'set_num_elements') {
        socket.write(`${JSON.stringify({status: 'success',
          num_elements: command.num_elements})}\n`);
        live.channels = command.num_elements;
        // Frequency changed before its command. The count stage must reject
        // this unexpected intermediate tuple without issuing another command.
        live.frequency = 102000000;
        socket.write(`${JSON.stringify(status(live))}\n`);
      } else {
        socket.write(`${JSON.stringify({status: 'success',
          frequency: command.frequency})}\n`);
      }
    });
  try {
    const error = await rejected(createKrakenControlClient({statusTimeoutMs: 100,
      readbackTimeoutMs: 60}).synchronize(config(staleAcrossOperations.port, {
      capture: {fc: 102000000}, device: {channel_count: 3}})),
    'KRAKEN_READBACK_TIMEOUT', /did not confirm/);
    assert.deepEqual(error.receiverSync.operations.map(item =>
      [item.operation, item.readbackMatched]), [
      ['set_frequency', false]
    ]);
  } finally { await staleAcrossOperations.close(); }

  const sampleState = {frequency: 204640000, sampleRate: 1024000,
    channels: 5, maximum: 5, reconfiguring: false};
  const sampleMismatch = await simulatedSuite(sampleState, () => {
    assert.fail('A sample-rate mismatch must be rejected before any command is sent.');
  });
  try {
    await rejected(createKrakenControlClient({statusTimeoutMs: 100,
      readbackTimeoutMs: 100}).synchronize(config(sampleMismatch.port)),
    'KRAKEN_SAMPLE_RATE_MISMATCH', /set when Suite starts/);
    assert.deepEqual(sampleMismatch.commands, []);
  } finally { await sampleMismatch.close(); }

  const widebandState = {frequency: 204640000, sampleRate: 2400000,
    channels: 5, maximum: 8, reconfiguring: false, mode: 'wideband'};
  const wideband = await simulatedSuite(widebandState, () => {
    assert.fail('Wideband mode must be rejected before sending a command.');
  });
  try {
    await rejected(createKrakenControlClient({statusTimeoutMs: 100,
      readbackTimeoutMs: 100}).synchronize(config(wideband.port,
      {capture: {fc: 205000000}})), 'KRAKEN_MODE_MISMATCH', /wideband mode/);
    assert.deepEqual(wideband.commands, []);
  } finally { await wideband.close(); }

  // Latest Suite exposes independent-tuner mode in the same status field as
  // wideband.  It is a valid Suite status but not coherent capture, so report
  // a mode refusal before writing any control command.
  const independentState = {frequency: 204640000, sampleRate: 2400000,
    channels: 5, maximum: 8, reconfiguring: false, mode: 'independent'};
  const independent = await simulatedSuite(independentState, () => {
    assert.fail('Independent mode must be rejected before sending a command.');
  });
  try {
    await rejected(createKrakenControlClient({statusTimeoutMs: 100,
      readbackTimeoutMs: 100}).synchronize(config(independent.port,
      {capture: {fc: 205000000}})), 'KRAKEN_MODE_MISMATCH', /independent mode/);
    assert.deepEqual(independent.commands, []);
  } finally { await independent.close(); }

  const rangeState = {frequency: 204640000, sampleRate: 2400000,
    channels: 5, maximum: 8, reconfiguring: false};
  const outOfRange = await simulatedSuite(rangeState, () => {
    assert.fail('Unadvertised wideband range must not be inferred.');
  });
  try {
    await rejected(createKrakenControlClient({statusTimeoutMs: 100,
      readbackTimeoutMs: 100}).synchronize(config(outOfRange.port,
      {capture: {fc: 2000000000}})), 'KRAKEN_FREQUENCY_NOT_AUTOMATABLE',
    /24–1766 MHz/);
    assert.deepEqual(outOfRange.commands, []);
  } finally { await outOfRange.close(); }

  const countState = {frequency: 204640000, sampleRate: 2400000,
    channels: 5, maximum: 5, reconfiguring: false};
  const tooMany = await simulatedSuite(countState, () => {
    assert.fail('An unavailable channel count must be rejected before sending.');
  });
  try {
    await rejected(createKrakenControlClient({statusTimeoutMs: 100,
      readbackTimeoutMs: 100}).synchronize(config(tooMany.port,
      {device: {channel_count: 8}})), 'KRAKEN_CHANNEL_COUNT_UNAVAILABLE',
    /5 configured channels/);
    assert.deepEqual(tooMany.commands, []);
  } finally { await tooMany.close(); }

  const countMatrixState = {frequency: 204640000, sampleRate: 2400000,
    channels: 5, maximum: 8, reconfiguring: false};
  const countMatrix = await simulatedSuite(countMatrixState,
    (command, socket, live) => {
      assert.equal(command.command, 'set_num_elements');
      socket.write(`${JSON.stringify({status: 'success',
        num_elements: command.num_elements})}\n`);
      live.reconfiguring = true;
      socket.write(`${JSON.stringify(status(live))}\n`);
      setTimeout(() => {
        live.channels = command.num_elements;
        live.reconfiguring = false;
        socket.write(`${JSON.stringify(status(live))}\n`);
      }, 2);
    });
  try {
    for (let channelCount = 2; channelCount <= 8; channelCount += 1) {
      const result = await createKrakenControlClient({statusTimeoutMs: 100,
        readbackTimeoutMs: 100}).synchronize(config(countMatrix.port,
        {device: {channel_count: channelCount}}));
      assert.equal(result.after.channelCount, channelCount,
        `${channelCount}-channel simulated readback`);
      assert.equal(result.after.reconfiguring, false,
        `${channelCount}-channel reconfiguration must finish`);
    }
  } finally { await countMatrix.close(); }

  // Final read-only verification must not drop reported calibration problems
  // after earlier valid IQ measurements. Stock omissions remain unknown and
  // compatible; verification never sends a command or invents RF proof.
  for (const {fields, error} of [
    {fields: {}},
    {fields: {phase_state: 4}},
    {fields: {phase_state: 4, calibration_state: 'CONVERGED', noise_source: false}},
    ...[{phase_state: '4'}, {phase_state: 4.5}, {phase_state: null},
      {noise_source: 'false'}, {noise_source: null}, {calibration_state: 'unknown'},
      {calibration_state: null}].map(fields => ({fields, error: 'KRAKEN_PROTOCOL_MISMATCH'})),
    ...[{phase_state: 0}, {noise_source: true}, {calibration_state: 'PENDING'}]
      .map(fields => ({fields, error: 'KRAKEN_CALIBRATION_UNVERIFIED'})),
    {fields: {calibration_state: 'FAILED'}, error: 'KRAKEN_CALIBRATION_FAILED'}
  ]) {
    const writes = [];
    const verification = await oneShotSuite(socket => {
      socket.on('data', chunk => writes.push(chunk.toString()));
      socket.end(JSON.stringify({...status({frequency: 204640000, sampleRate: 2400000,
        channels: 5, maximum: 5, reconfiguring: false}), ...fields}) + '\n');
    });
    try {
      const promise = createKrakenControlClient({statusTimeoutMs: 100,
        readbackTimeoutMs: 100}).verify(config(verification.port));
      if (error) await assert.rejects(promise, caught => caught.code === error &&
        caught.receiverSync.operations.length === 0, JSON.stringify(fields));
      else {
        const receipt = await promise;
        assert.equal(receipt.status, 'already-matched');
        assert.equal(receipt.calibrationVerified, false);
        assert.equal(receipt.hardwareVerified, false);
      }
      assert.deepEqual(writes, [], 'Read-only verification must not write receiver commands');
    } finally { await verification.close(); }
  }

  const malformed = await oneShotSuite(socket => socket.end('{not-json}\n'));
  try {
    await rejected(createKrakenControlClient({statusTimeoutMs: 100,
      readbackTimeoutMs: 100}).synchronize(config(malformed.port)),
    'KRAKEN_PROTOCOL_MISMATCH', /malformed control data/);
  } finally { await malformed.close(); }

  const invalidStatus = await oneShotSuite(socket => socket.end(
    `${JSON.stringify({settings: {center_freq: 204640000}})}\n`));
  try {
    await rejected(createKrakenControlClient({statusTimeoutMs: 100,
      readbackTimeoutMs: 100}).synchronize(config(invalidStatus.port)),
    'KRAKEN_PROTOCOL_MISMATCH', /missing tuning/);
  } finally { await invalidStatus.close(); }

  const sweepMode = await simulatedSuite({frequency: 204640000, sampleRate: 2400000,
    channels: 5, maximum: 5, reconfiguring: false, mode: 'sweep'});
  try {
    await rejected(createKrakenControlClient({statusTimeoutMs: 100,
      readbackTimeoutMs: 100}).synchronize(config(sweepMode.port)),
    'KRAKEN_MODE_MISMATCH', /sweep mode/i);
  } finally { await sweepMode.close(); }

  const closed = await oneShotSuite(socket => socket.end());
  try {
    await rejected(createKrakenControlClient({statusTimeoutMs: 100,
      readbackTimeoutMs: 100}).synchronize(config(closed.port)),
    'KRAKEN_CONNECTION_CLOSED', /closed.*before/i);
  } finally { await closed.close(); }

  const before = config(8092);
  const same = JSON.parse(JSON.stringify(before));
  same.location = {rx: {name: 'changed only locally'}};
  assert.equal(requiresReceiverSynchronization(before, same), false);
  same.capture.fc += 1;
  assert.equal(requiresReceiverSynchronization(before, same), true);
  same.capture.replay.state = true;
  assert.equal(requiresReceiverSynchronization(before, same), false);

  const direct = {capture: {replay: {state: false}, device: {type: 'Usrp'}}};
  assert.deepEqual(receiverAcceptanceBoundary(direct), {
    receiverType: 'Usrp', mode: 'live',
    configurationAuthority: 'VectorWarp startup configuration',
    writePath: 'processor startup through UHD multi_usrp',
    acknowledgement: 'processor startup receipt includes validated per-channel UHD getter readback',
    positiveAppliedAcknowledgement: true,
    readbackBoundary: 'UHD startup getters and radar status confirm frequency, rate, gain, antenna, and subdevice mapping before streaming; this is device-API configuration readback, not physical RF verification.',
    hardwareReadback: true, physicalReceiverVerified: false
  });
  const hackrfDirect = {capture: {replay: {state: false}, device: {type: 'HackRF'}}};
  assert.deepEqual(receiverAcceptanceBoundary(hackrfDirect), {
    receiverType: 'HackRF', mode: 'live',
    configurationAuthority: 'VectorWarp startup configuration',
    writePath: 'processor startup through two serial-selected libhackrf devices',
    acknowledgement: 'processor startup receipt confirms exact serial resolution and successful open/set/start return codes',
    positiveAppliedAcknowledgement: true,
    readbackBoundary: 'Setter acceptance is preserved in fresh radar status, but no post-set frequency, rate, gain, amplifier, clock, or synchronization readback is available.',
    hardwareReadback: false, physicalReceiverVerified: false
  });
  const synchronizer = createReceiverSynchronizer({kraken: {
    synchronize: async () => assert.fail('Direct receivers have no external synchronization call.')
  }});
  assert.equal((await synchronizer.synchronize(direct, direct)).status, 'not-required');

  console.log('receiver synchronization protocol tests passed (simulated Suite only)');
})().catch(error => {
  console.error(error.stack || error);
  process.exitCode = 1;
});
