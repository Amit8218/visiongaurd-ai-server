/**
 * Test script to verify POST /api/v1/alerts with multipart upload
 */
const fs = require('fs');
const path = require('path');
const http = require('http');

// Find a test image
let sampleImagePath = path.join(__dirname, '..', 'debug_snapshot.jpg');
if (!fs.existsSync(sampleImagePath)) {
  sampleImagePath = path.join(__dirname, '..', 'user_person_crop.jpg');
}

const boundary = '----WebKitFormBoundaryTest123456';
const metadataJSON = JSON.stringify({
  device_id: 'Unit 1',
  label: 'HUMAN',
  confidence: 0.94,
  vision_mode: 'DAY'
});

let imageBuffer = Buffer.from([0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 0x4A, 0x46, 0x49, 0x46, 0x00, 0x01, 0xFF, 0xD9]); // Minimal valid JPEG
if (fs.existsSync(sampleImagePath)) {
  imageBuffer = fs.readFileSync(sampleImagePath);
  console.log(`Using real sample image from: ${sampleImagePath} (${imageBuffer.length} bytes)`);
} else {
  console.log('Using synthetic minimal JPEG buffer');
}

const part1 = `--${boundary}\r\n` +
  `Content-Disposition: form-data; name="metadata"\r\n` +
  `Content-Type: application/json\r\n\r\n` +
  `${metadataJSON}\r\n`;

const part2Header = `--${boundary}\r\n` +
  `Content-Disposition: form-data; name="snapshot"; filename="snapshot.jpg"\r\n` +
  `Content-Type: image/jpeg\r\n\r\n`;

const footer = `\r\n--${boundary}--\r\n`;

const payload = Buffer.concat([
  Buffer.from(part1, 'utf8'),
  Buffer.from(part2Header, 'utf8'),
  imageBuffer,
  Buffer.from(footer, 'utf8')
]);

const req = http.request({
  hostname: 'localhost',
  port: 5000,
  path: '/api/v1/alerts',
  method: 'POST',
  headers: {
    'Content-Type': `multipart/form-data; boundary=${boundary}`,
    'Content-Length': payload.length
  }
}, (res) => {
  let responseData = '';
  res.on('data', chunk => { responseData += chunk; });
  res.on('end', () => {
    console.log(`HTTP Status: ${res.statusCode}`);
    console.log('Response:', responseData);
  });
});

req.on('error', (err) => {
  console.error('Request failed:', err.message);
});

req.write(payload);
req.end();
