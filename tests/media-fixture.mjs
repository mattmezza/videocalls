export async function makeMediaFixture(id, settings = {}) {
  function visuals(width, height, fps, screen) {
    const canvas = document.createElement("canvas");
    canvas.width = width;
    canvas.height = height;
    const context = canvas.getContext("2d");
    let frame = 0;
    function draw() {
      context.fillStyle = screen ? "#0f141a" : "#285452";
      context.fillRect(0, 0, width, height);
      context.fillStyle = "#f1f5f6";
      context.font = `${screen ? 22 : 45}px monospace`;
      for (let i = 0; i < (screen ? 28 : 2); i++)
        context.fillText(screen ? `  ${i + 1}    WebRTC screen detail  ${id}   0123456789   sample frame ${frame}` : `${id}    ${frame}`,
          18, 55 + i * (screen ? 28 : 60));
      context.fillStyle = "#ff9460";
      context.fillRect((frame++ * 5) % (width - 80), height - 75, 80, 50);
    }
    draw();
    const timer = setInterval(draw, 1000 / fps);
    const stream = canvas.captureStream(fps);
    window.cleanup.push(() => clearInterval(timer));
    return stream;
  }
  window.cleanup = [];
  const camera = visuals(settings.width || 960, settings.height || 540, settings.fps || 20, false);
  const audio = new AudioContext();
  await audio.resume();
  const tone = audio.createOscillator(), destination = audio.createMediaStreamDestination(), gain = audio.createGain();
  tone.frequency.value = 280 + id.length * 23;
  gain.gain.value = 0.09;
  tone.connect(gain).connect(destination);
  tone.start();
  window.cleanup.push(() => audio.close());
  camera.addTrack(destination.stream.getAudioTracks()[0]);
  return { camera, screen: () => visuals(1920, 1080, 12, true) };
}
