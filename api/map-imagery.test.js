const assert = require('assert');
const fs = require('fs');
const os = require('os');
const path = require('path');
const {readManifest} = require('./map-imagery');

const root = fs.mkdtempSync(path.join(os.tmpdir(), 'vectorwarp-map-imagery-'));
try {
  assert.deepEqual(readManifest(root), {available: false});
  fs.writeFileSync(path.join(root, 'manifest.json'), JSON.stringify({
    source: 'NAIP', label: 'Pittsburgh aerial', bounds: [-81, 40, -79, 41], minzoom: 6, maxzoom: 16
  }));
  assert.deepEqual(readManifest(root), {
    available: true, source: 'NAIP', label: 'Pittsburgh aerial',
    bounds: [-81, 40, -79, 41], minzoom: 6, maxzoom: 16,
    attribution: 'USGS, USDA, The National Map'
  });
  fs.writeFileSync(path.join(root, 'manifest.json'), JSON.stringify({
    source: 'NAIP', bounds: [-82, 39, -78, 42], minzoom: 6, maxzoom: 16,
    zoom_tiers: [
      {id: 'overview', bounds: [-82, 39, -78, 42], minzoom: 6, maxzoom: 9},
      {id: 'unsafe id!', bounds: [-81, 40, -79, 41], minzoom: 10, maxzoom: 12},
      {id: 'invalid', bounds: [0], minzoom: 12, maxzoom: 10}
    ]
  }));
  assert.deepEqual(readManifest(root).zoom_tiers, [
    {id: 'overview', bounds: [-82, 39, -78, 42], minzoom: 6, maxzoom: 9},
    {id: 'unsafe-id-', bounds: [-81, 40, -79, 41], minzoom: 10, maxzoom: 12}
  ]);
  const serverSource = fs.readFileSync(path.join(__dirname, 'server.js'), 'utf8');
  assert.ok(serverSource.indexOf('installNodeFederation(app') < serverSource.indexOf('installMapImageryRoutes(app)'),
    'Map imagery routes must register after node federation middleware so X-VectorWarp-Node-Id is attached');
  assert.match(serverSource, /ECONNRESET\|EPIPE\|ETIMEDOUT/,
    'Fresh data stream connections clear stale transient socket reset errors');
  assert.match(serverSource, /SHORT_PAGE_REDIRECTS[\s\S]*\/map[\s\S]*\/settings[\s\S]*\/diagnostics/,
    'Short top-level routes redirect cleanly to canonical UI pages');
  console.log('map imagery manifest tests passed');
} finally { fs.rmSync(root, {recursive: true, force: true}); }
