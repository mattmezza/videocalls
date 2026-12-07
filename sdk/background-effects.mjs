const frameRate = 15;
const maskWidth = 256;
const maskHeight = 144;

export function supportsBackgroundEffects() {
  return typeof globalThis.HTMLCanvasElement?.prototype.captureStream === "function" &&
    typeof globalThis.createImageBitmap === "function";
}

function drawCover(context, image, width, height) {
  const scale = Math.max(width / image.width, height / image.height);
  const imageWidth = image.width * scale, imageHeight = image.height * scale;
  context.drawImage(image, (width - imageWidth) / 2, (height - imageHeight) / 2, imageWidth, imageHeight);
}

async function loadImage(source, signal) {
  if (source instanceof Blob) return createImageBitmap(source);
  const response = await fetch(source, { signal });
  if (!response.ok) throw new Error("The background image could not be loaded.");
  return createImageBitmap(await response.blob());
}

export function createBackgroundProcessor({ mode, image, assetsUrl } = {}) {
  if (mode !== "blur" && mode !== "image") throw new TypeError("Expected a blur or image background");
  if (mode === "image" && !image) throw new TypeError("A background image is required");
  const assets = new URL(assetsUrl || "./effects/", import.meta.url);
  if (!assets.pathname.endsWith("/")) assets.pathname += "/";

  return async (track, { signal, onError }) => {
    signal.throwIfAborted();
    if (!supportsBackgroundEffects()) throw new Error("Camera background effects are unavailable in this browser.");
    const source = document.createElement("video");
    source.muted = true;
    source.playsInline = true;
    const canvas = document.createElement("canvas");
    const context = canvas.getContext("2d");
    const frame = document.createElement("canvas");
    const frameContext = frame.getContext("2d");
    const mask = document.createElement("canvas");
    mask.width = maskWidth;
    mask.height = maskHeight;
    const maskContext = mask.getContext("2d", { willReadFrequently: true });
    const maskPixels = maskContext.createImageData(maskWidth, maskHeight);
    const blur = document.createElement("canvas");
    const blurContext = blur.getContext("2d");
    let tf, model, picture, output, callback, timer;
    let lastFrame = -Infinity;

    function dispose() {
      signal.removeEventListener("abort", dispose);
      if (callback !== undefined) source.cancelVideoFrameCallback(callback);
      clearTimeout(timer);
      output?.stop();
      source.pause();
      source.srcObject = null;
      picture?.close();
      picture = null;
      model?.dispose();
      model = null;
    }

    function composite(values) {
      for (let i = 0; i < values.length; i++) {
        maskPixels.data[i * 4 + 3] = (values[i] - 0.35) * (255 / 0.5);
      }
      maskContext.putImageData(maskPixels, 0, 0);

      const { width, height } = canvas;
      context.globalCompositeOperation = "copy";
      context.drawImage(mask, 0, 0, width, height);
      context.globalCompositeOperation = "source-in";
      context.drawImage(frame, 0, 0, width, height);
      context.globalCompositeOperation = "destination-over";
      if (picture) {
        drawCover(context, picture, width, height);
      } else if ("filter" in context) {
        const radius = Math.max(8, Math.round(Math.min(width, height) / 28));
        const pad = radius * 2;
        context.filter = `blur(${radius}px)`;
        context.drawImage(frame, -pad, -pad, width + pad * 2, height + pad * 2);
        context.filter = "none";
      } else {
        blurContext.drawImage(frame, 0, 0, blur.width, blur.height);
        context.drawImage(blur, 0, 0, width, height);
      }
      context.globalCompositeOperation = "source-over";
    }

    async function draw(now) {
      const { videoWidth, videoHeight } = source;
      if (!videoWidth || !videoHeight) throw new Error("The camera has no video frames.");
      const scale = Math.min(1, 960 / Math.max(videoWidth, videoHeight), 540 / Math.min(videoWidth, videoHeight));
      const width = Math.max(2, Math.round(videoWidth * scale / 2) * 2);
      const height = Math.max(2, Math.round(videoHeight * scale / 2) * 2);
      if (frame.width !== width || frame.height !== height) {
        frame.width = canvas.width = width;
        frame.height = canvas.height = height;
        blur.width = Math.max(2, Math.round(width / 28));
        blur.height = Math.max(2, Math.round(height / 28));
      }
      frameContext.drawImage(source, 0, 0, width, height);
      maskContext.drawImage(frame, 0, 0, maskWidth, maskHeight);
      const person = tf.tidy(() => {
        const pixels = tf.browser.fromPixels(mask).toFloat().div(255).expandDims(0);
        // The model returns background confidence in channel 0 and person confidence in channel 1.
        return model.predict(pixels).slice([0, 0, 0, 1], [1, maskHeight, maskWidth, 1]);
      });
      try {
        const values = await person.data();
        signal.throwIfAborted();
        composite(values);
      } finally {
        person.dispose();
      }
      lastFrame = now;
    }

    async function render(now) {
      if (signal.aborted) return;
      try {
        if (now - lastFrame >= 1000 / frameRate - 3) await draw(now);
        schedule();
      } catch (error) {
        dispose();
        if (!signal.aborted) onError(error);
      }
    }

    function schedule() {
      if (source.requestVideoFrameCallback) callback = source.requestVideoFrameCallback(render);
      else timer = setTimeout(() => render(performance.now()), 1000 / frameRate);
    }

    signal.addEventListener("abort", dispose, { once: true });
    try {
      if (mode === "image") picture = await loadImage(image, signal);
      signal.throwIfAborted();
      tf = await import(new URL("tf.mjs", assets).href);
      signal.throwIfAborted();
      await tf.ready();
      signal.throwIfAborted();
      model = await tf.loadGraphModel(new URL("model.json", assets).href, { requestInit: { signal } });
      signal.throwIfAborted();
      source.srcObject = new MediaStream([track]);
      await source.play();
      signal.throwIfAborted();
      await draw(performance.now());
      [output] = canvas.captureStream(frameRate).getVideoTracks();
      output.contentHint = "motion";
      schedule();
      return output;
    } catch (error) {
      dispose();
      throw error;
    }
  };
}
