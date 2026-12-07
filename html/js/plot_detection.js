var plotted = false;
var range_x = [];
var range_y = [];
var detectionHistory = [];
var detectionHistoryByChannel = new Map();
var multiChannelPalette = ['#ff8754', '#4dd4b0', '#70a7ff', '#f7c75f', '#d995ff', '#ff8298', '#6ee7b7', '#93c5fd'];
var multiChannelController = null;
var singleChannelController = null;
var activeDetectionMode = 'single';

function detectionSearchWindow(config) {
  const ambiguity = config?.process?.ambiguity || {};
  const sampleRate = Number(config?.capture?.fs);
  const delayMin = Number(ambiguity.delayMin);
  const delayMax = Number(ambiguity.delayMax);
  const dopplerMin = Number(ambiguity.dopplerMin);
  const dopplerMax = Number(ambiguity.dopplerMax);
  // Native delay is excess-path samples, so c/fs is kilometres per bin.
  const kmPerBin = Number.isFinite(sampleRate) && sampleRate > 0 ? 299792.458 / sampleRate : null;
  const x = kmPerBin && Number.isFinite(delayMin) && Number.isFinite(delayMax) && delayMax > delayMin ?
    [Math.max(0, delayMin * kmPerBin), delayMax * kmPerBin] : null;
  const y = Number.isFinite(dopplerMin) && Number.isFinite(dopplerMax) && dopplerMax > dopplerMin ?
    [dopplerMin, dopplerMax] : null;
  return {x, y};
}

// setup API
var urlDetection = null;

function accumulateDetectionHistory(frame) {
  if (typeof window === 'undefined' || window.vectorwarpDetectionHistory !== true) return frame;
  const stamp = Array.isArray(frame?.timestamp) ? frame.timestamp.at(-1) : frame?.timestamp;
  const delays = Array.isArray(frame?.delay) ? frame.delay : [];
  const dopplers = Array.isArray(frame?.doppler) ? frame.doppler : [];
  delays.forEach((delay, index) => detectionHistory.push({timestamp: stamp,
    delay, doppler: dopplers[index]}));
  detectionHistory = detectionHistory.slice(-2000);
  return {timestamp: detectionHistory.map(item => item.timestamp),
    delay: detectionHistory.map(item => item.delay),
    doppler: detectionHistory.map(item => item.doppler)};
}

// setup plotly
var layout = VectorWarpPlotTheme.cartesianLayout('vectorwarp-detections', xTitle, yTitle);
var config = VectorWarpPlotTheme.config(true);

// setup plotly data
var data = [];

Plotly.react('data', data, layout, config);

// callback function
async function renderDetection(data) {
  data = accumulateDetectionHistory(data);

  if (xVariable === 'timestamp')
    data[xVariable] = data[xVariable].map(value => new Date(value));

  // case draw new plot
  if (!plotted) {
    var trace1 = {
        name: radarVisualSemantics.labels.detection,
        legendrank: radarVisualSemantics.legendRank.detection,
        x: data[xVariable],
        y: data[yVariable],
        mode: 'markers',
        marker: {size: 8, color: radarVisualSemantics.colors.detection, opacity: .68, symbol: 'circle'},
        type: 'scatter'
    };

    var data_trace = [trace1];
    await Plotly.react('data', data_trace, layout, config);
    plotted = true;
  }
  // case update plot
  else {
    var trace_update = {
      x: [data[xVariable]],
      y: [data[yVariable]]
    };
    await Plotly.update('data', trace_update);
  }
}

async function readMultiChannelDetections(fleet) {
  const channels = Array.isArray(fleet?.channels) ? fleet.channels : [];
  const byNode = new Map();
  for (const channel of channels) {
    const key = channel.nodeId || 'local';
    if (!byNode.has(key)) byNode.set(key, []);
    byNode.get(key).push(channel);
  }
  const perNode = await Promise.all([...byNode.values()].map(async nodeChannels => {
    const results = new Array(nodeChannels.length);
    let cursor = 0;
    const workers = Math.min(3, nodeChannels.length);
    await Promise.all(Array.from({length: workers}, async () => {
      while (cursor < nodeChannels.length) {
        const index = cursor++;
        const channel = nodeChannels[index];
        try {
          const url = federatedChannelUrl(radarPresentationUrl('/api/detection'), channel);
          const value = await fetchCachedJsonResource(url, {direct: true}, {freshMs: 0, awaitFresh: true});
          results[index] = {channel, value};
        } catch (_) {
          results[index] = {channel, value: null};
        }
      }
    }));
    return results;
  }));
  return perNode.flat();
}

async function renderMultiChannelDetections(fleet) {
  const results = await readMultiChannelDetections(fleet);
  const multipleNodes = (fleet?.nodes || []).filter(node => node.role !== 'coordinator').length > 1;
  const keepHistory = typeof window !== 'undefined' && window.vectorwarpDetectionHistory === true;
  const traces = results.map(({channel, value}, index) => {
    const key = `${channel.nodeId}::${channel.item?.id || 'primary'}`;
    const id = channel.item?.id === 'primary' ? 'Primary' : (channel.item?.id || 'Primary');
    const name = multipleNodes && channel.nodeLabel ? `${channel.nodeLabel} · ${id}` : id;
    const stamp = Array.isArray(value?.timestamp) ? value.timestamp.at(-1) : value?.timestamp;
    const delays = Array.isArray(value?.delay) ? value.delay : [];
    const dopplers = Array.isArray(value?.doppler) ? value.doppler : [];
    let series;
    if (keepHistory) {
      const prior = detectionHistoryByChannel.get(key) || [];
      const lastStamp = prior.at(-1)?.timestamp;
      if (stamp !== undefined && stamp !== null && stamp !== lastStamp) {
        delays.forEach((delay, idx) => prior.push({timestamp: stamp, delay, doppler: dopplers[idx]}));
      }
      const trimmed = prior.slice(-600);
      detectionHistoryByChannel.set(key, trimmed);
      series = {
        timestamp: trimmed.map(item => new Date(item.timestamp)),
        delay: trimmed.map(item => item.delay),
        doppler: trimmed.map(item => item.doppler)
      };
    } else {
      series = {
        timestamp: delays.map(() => stamp ? new Date(stamp) : null),
        delay: delays,
        doppler: dopplers
      };
    }
    return {
      name,
      x: series[xVariable],
      y: series[yVariable],
      mode: 'markers',
      type: 'scatter',
      marker: {size: 8, color: multiChannelPalette[index % multiChannelPalette.length], opacity: .78, symbol: 'circle'}
    };
  });
  const multiLayout = {
    ...layout,
    showlegend: true,
    legend: {orientation: 'h', bgcolor: 'rgba(41,32,28,0.85)', bordercolor: '#47362e', borderwidth: 1},
    xaxis: {...layout.xaxis, autorange: true},
    yaxis: {...layout.yaxis, autorange: true}
  };
  await Plotly.react('data', traces, multiLayout, config);
}

function syncDetectionScope() {
  if (typeof getSharedScope !== 'function' || typeof startRadarUpdates !== 'function' ||
      typeof federatedChannelUrl !== 'function') return;
  const scope = getSharedScope();
  const fleet = scope?.fleet;
  const multiWanted = scope?.mode === 'channel-all' && scope?.isAll === true &&
    ((fleet?.channels?.length || 0) > 1 || (fleet?.nodes?.length || 0) > 1);
  if (multiWanted) {
    if (activeDetectionMode === 'all') { multiChannelController?.refresh?.(); return; }
    activeDetectionMode = 'all';
    singleChannelController?.stop?.();
    detectionHistory = [];
    detectionHistoryByChannel.clear();
    plotted = false;
    multiChannelController?.stop?.();
    multiChannelController = startRadarUpdates(() => renderMultiChannelDetections(fleet), 1000);
  } else if (activeDetectionMode === 'all') {
    activeDetectionMode = 'single';
    multiChannelController?.stop?.();
    multiChannelController = null;
    detectionHistoryByChannel.clear();
    detectionHistory = [];
    plotted = false;
    singleChannelController?.start?.();
  }
}

async function configureDetectionChannel(context) {
  detectionHistory = [];
  plotted = false;
  urlDetection = radarDisplayUrl('detection', undefined, context);
  if (typeof window !== 'undefined' && window.vectorwarpDetectionHistory !== true &&
      typeof getRadarRuntimeConfig === 'function') {
    try {
      const runtime = await getRadarRuntimeConfig();
      const selected = typeof selectedIlluminatorConfig === 'function' ?
        selectedIlluminatorConfig(runtime, context) : runtime;
      const search = detectionSearchWindow(selected);
      if (search.x) {
        layout.xaxis.autorange = false;
        layout.xaxis.range = search.x;
      }
      if (search.y) {
        layout.yaxis.autorange = false;
        layout.yaxis.range = search.y;
      }
      if (search.x || search.y) await Plotly.relayout('data', {
        ...(search.x ? {'xaxis.autorange': false, 'xaxis.range': search.x} : {}),
        ...(search.y ? {'yaxis.autorange': false, 'yaxis.range': search.y} : {})
      });
    } catch (_) { /* Live detections still render if runtime metadata is delayed. */ }
  }
}
var vectorwarpDetectionReady = startRadarDisplay('detection', renderDetection,
  {url: () => urlDetection, configure: configureDetectionChannel}).then(controller => {
  singleChannelController = controller;
  syncDetectionScope();
  return controller;
});
if (typeof window !== 'undefined' && typeof window.addEventListener === 'function') {
  window.addEventListener('vectorwarp:scope-change', syncDetectionScope);
  window.addEventListener('vectorwarp:illuminator-catalog-ready', syncDetectionScope);
}
