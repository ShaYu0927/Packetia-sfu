(async () => {
  const sleep = ms => new Promise(resolve => setTimeout(resolve, ms));
  try {
    for (let n = 0; !window.demo && n < 100; n++) await sleep(100);
    if (!window.demo) throw new Error('Test page did not initialize');
    const rawIndex = webrtcperf.config?.WEBRTC_PERF_INDEX ?? webrtcperf.WEBRTC_PERF_INDEX;
    if (rawIndex === undefined || rawIndex === null || rawIndex === '') throw new Error('Missing webrtcperf page index');
    const index = Number(rawIndex);
    if (!Number.isInteger(index) || index < 0) throw new Error('Invalid webrtcperf page index');
    const publisher = index === 0;
    document.getElementById('role').value = publisher ? 'publisher' : 'viewer';
    await window.demo.join();
    if (publisher) {
      await window.demo.publish();
      console.log('PERF: publisher started');
    } else {
      let tracks = [];
      for (let n = 0; n < 120 && !tracks.length; n++) {
        tracks = await window.demo.refreshTracks();
        if (!tracks.length) await sleep(1000);
      }
      if (!tracks.length) throw new Error('No publisher tracks after 120 seconds');
      await window.demo.watch(tracks[0].publisher_id);
      console.log('PERF: viewer subscribed');
    }
  } catch (error) {
    console.error('PERF: setup failed', error);
    document.getElementById('error').textContent = `PERF: ${error.message}`;
  }
})();
