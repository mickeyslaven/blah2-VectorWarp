(function () {
  'use strict';

  const kind = document.body.dataset.consolidatedView;
  const choices = {
    diagnostics: ['activity', 'timing', 'health'],
    signal: ['spectrum', 'maxhold'],
    detection: ['range', 'doppler', 'range-doppler']
  };
  const defaults = {diagnostics: 'activity', signal: 'spectrum', detection: 'range-doppler'};
  const params = new URLSearchParams(window.location.search);
  const requested = params.get('view') || params.get('tab');
  const view = choices[kind]?.includes(requested) ? requested : defaults[kind];
  const titles = {
    diagnostics: {activity: 'Activity', timing: 'Timing', health: 'Health'},
    signal: {spectrum: 'Reference spectrum', maxhold: 'Maximum hold'},
    detection: {range: 'Range history', doppler: 'Doppler history', 'range-doppler': 'Range–Doppler'}
  };
  const title = titles[kind]?.[view];
  if (title) {
    document.getElementById('view-title').textContent = title;
    document.title = `VectorWarp · ${title}`;
  }

  document.querySelectorAll('.view-tabs [data-view]').forEach(link => {
    const active = link.dataset.view === view;
    link.classList.toggle('active', active);
    if (active) link.setAttribute('aria-current', 'page');
    else link.removeAttribute('aria-current');
  });

  function load(source) {
    const script = document.createElement('script');
    script.src = source;
    script.defer = false;
    document.body.appendChild(script);
  }

  if (kind === 'diagnostics') {
    const content = document.getElementById('consolidated-content');
    if (view === 'timing') {
      window.xTitle = 'Timestamp';
      window.yTitle = 'Stage time (ms)';
      content.innerHTML = '<section class="timing-summary" id="presentation-timing" aria-live="polite"><div><strong>Connecting</strong><span>Presentation timing</span></div></section><section class="panel"><div class="visualization" id="data"></div></section>';
      load('../../js/plot_timing.js?v=ui-consistency-35');
    } else {
      document.body.dataset.insightView = view;
      content.innerHTML = '<div id="view-root"></div>';
      load('../../js/insights.js?v=stats-policy-38');
    }
  } else if (kind === 'signal') {
    if (view === 'maxhold') {
      // Multi-lane frames do not flow through the legacy primary-only stash.
      // Build the decaying hold in this browser from the explicitly selected
      // lane's live map instead.
      window.urlMap = '/api/map';
      window.vectorwarpMapMode = 'maxhold';
      load('../../js/plot_map.js?v=ui-consistency-40');
    } else load('../../js/plot_spectrum.js?v=ui-consistency-35');
  } else if (kind === 'detection') {
    const variables = {
      range: ['Timestamp', 'Bistatic Range (km)', 'timestamp', 'delay'],
      doppler: ['Timestamp', 'Bistatic Doppler (Hz)', 'timestamp', 'doppler'],
      'range-doppler': ['Bistatic Range (km)', 'Bistatic Doppler (Hz)', 'delay', 'doppler']
    }[view];
    [window.xTitle, window.yTitle, window.xVariable, window.yVariable] = variables;
    window.vectorwarpDetectionHistory = view !== 'range-doppler';
    load('../../js/plot_detection.js?v=ui-consistency-32');
  }
}());
