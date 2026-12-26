addEventListener('install', e => e.waitUntil(caches.open('w').then(c => c.put('/w', new Response(new Uint8Array(100 * 1024))))));
addEventListener('activate', e => e.waitUntil(clients.claim()));
addEventListener('fetch', e => { if (e.request.url.endsWith('/asked')) e.respondWith(new Response('w')) });
