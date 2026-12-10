import { loadSegmenter, maskHeight, maskWidth } from "./background-segmenter.mjs";

const frameRate = 30;
const workerUrl = new URL("./background-segmenter.mjs", import.meta.url);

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

async function workerSegmenter(assets, signal) {
  const input = document.createElement("canvas");
  input.width = maskWidth;
  input.height = maskHeight;
  const context = input.getContext("2d");
  const worker = new Worker(workerUrl, { type: "module" });
  let pending, failure;

  function close(error) {
    failure ||= error;
    worker.terminate();
    pending?.reject(failure);
    pending = null;
    signal.removeEventListener("abort", abort);
  }

  const abort = () => close(signal.reason);
  signal.addEventListener("abort", abort, { once: true });
  worker.onmessage = ({ data }) => {
    const request = pending;
    pending = null;
    if (data.error) request?.reject(new Error(data.error));
    else request?.resolve(data.mask);
  };
  worker.onerror = () => close(new Error("The camera segmentation worker failed."));
  worker.onmessageerror = worker.onerror;

  function request(message, transfer) {
    if (failure) throw failure;
    return new Promise((resolve, reject) => {
      worker.postMessage(message, transfer);
      pending = { resolve, reject };
    });
  }

  try {
    await request({ assets: assets.href }, []);
    return {
      async mask(source) {
        context.drawImage(source, 0, 0, maskWidth, maskHeight);
        const frame = await createImageBitmap(input);
        try {
          signal.throwIfAborted();
          return await request({ frame }, [frame]);
        } finally {
          frame.close();
        }
      },
      close: () => close(new Error("The camera segmentation worker was stopped.")),
    };
  } catch (error) {
    close(error);
    throw error;
  }
}

async function startSegmenter(assets, signal) {
  if (workerUrl.origin === location.origin && typeof Worker === "function" && typeof OffscreenCanvas === "function") {
    try {
      return await workerSegmenter(assets, signal);
    } catch {
      signal.throwIfAborted();
    }
  }
  return loadSegmenter(assets, document.createElement("canvas"), signal);
}

export function createBackgroundProcessor({ mode, image, strength = "standard", assetsUrl } = {}) {
  if (mode !== "blur" && mode !== "image") throw new TypeError("Expected a blur or image background");
  if (mode === "image" && !image) throw new TypeError("A background image is required");
  const assets = new URL(assetsUrl || "./effects/", import.meta.url);
  if (!assets.pathname.endsWith("/")) assets.pathname += "/";

  return async (track, { signal, onError }) => {
    signal.throwIfAborted();
    if (!supportsBackgroundEffects()) throw new Error("Camera background effects are unavailable in this browser.");
    const source = document.createElement("video");
    source.muted = source.playsInline = true;
    const canvas = document.createElement("canvas");
    const context = canvas.getContext("2d");
    const mask = document.createElement("canvas");
    mask.width = maskWidth;
    mask.height = maskHeight;
    const maskContext = mask.getContext("2d");
    const blur = document.createElement("canvas");
    const blurContext = blur.getContext("2d");
    const portrait = strength === "portrait";
    let segmenter, picture, output, callback, timer;
    let nextFrame = 0, lastMediaTime = -1, nextMask = 0, blurPadding = 0;
    let segmenting = false, stopped = false;

    function dispose() {
      if (stopped) return;
      stopped = true;
      signal.removeEventListener("abort", dispose);
      if (callback !== undefined) source.cancelVideoFrameCallback(callback);
      clearTimeout(timer);
      output?.stop();
      source.pause();
      source.srcObject = null;
      picture?.close();
      segmenter?.close();
    }

    async function updateMask() {
      segmenting = true;
      const started = performance.now();
      const pixels = await segmenter.mask(source);
      if (stopped) return;
      maskContext.putImageData(new ImageData(pixels, maskWidth, maskHeight), 0, 0);
      // Limit segmentation to 20 Hz and yield more time to capture/encode on slow devices.
      nextMask = started + Math.max(50, (performance.now() - started) * 2);
      segmenting = false;
    }

    function draw() {
      const { videoWidth, videoHeight } = source;
      if (!videoWidth || !videoHeight) throw new Error("The camera has no video frames.");
      const scale = Math.min(1, 960 / Math.max(videoWidth, videoHeight), 540 / Math.min(videoWidth, videoHeight));
      const width = Math.max(2, Math.round(videoWidth * scale / 2) * 2);
      const height = Math.max(2, Math.round(videoHeight * scale / 2) * 2);
      if (canvas.width !== width || canvas.height !== height) {
        canvas.width = width;
        canvas.height = height;
        const reduction = "filter" in blurContext ? 6 : portrait ? 12 : 28;
        blur.width = Math.max(2, Math.round(width / reduction));
        blur.height = Math.max(2, Math.round(height / reduction));
        if ("filter" in blurContext) {
          const radius = Math.max(0.6, Math.min(blur.width, blur.height) / (portrait ? 65 : 28));
          blurPadding = Math.ceil(radius * 2);
          blurContext.filter = `blur(${radius}px)`;
        }
        blurContext.globalCompositeOperation = "copy";
      }

      context.globalCompositeOperation = "copy";
      context.drawImage(mask, 0, 0, width, height);
      context.globalCompositeOperation = "source-in";
      context.drawImage(source, 0, 0, width, height);
      context.globalCompositeOperation = "destination-over";
      if (picture) {
        drawCover(context, picture, width, height);
      } else {
        const pad = blurPadding;
        blurContext.drawImage(source, -pad, -pad, blur.width + pad * 2, blur.height + pad * 2);
        context.drawImage(blur, 0, 0, width, height);
      }
      context.globalCompositeOperation = "source-over";
    }

    function fail(error) {
      if (stopped) return;
      dispose();
      onError(error);
    }

    function render(now, metadata) {
      if (stopped) return;
      try {
        const mediaTime = metadata?.mediaTime ?? source.currentTime;
        if (mediaTime !== lastMediaTime && now >= nextFrame - 3) {
          draw();
          output.requestFrame?.();
          nextFrame = Math.max(now, nextFrame + 1000 / frameRate);
          lastMediaTime = mediaTime;
          if (!segmenting && now >= nextMask) updateMask().catch(fail);
        }
        schedule();
      } catch (error) {
        fail(error);
      }
    }

    function schedule() {
      if (source.requestVideoFrameCallback) callback = source.requestVideoFrameCallback(render);
      else timer = setTimeout(() => render(performance.now()), 1000 / frameRate);
    }

    signal.addEventListener("abort", dispose, { once: true });
    try {
      source.srcObject = new MediaStream([track]);
      await source.play();
      signal.throwIfAborted();
      if (mode === "image") {
        picture = await loadImage(image, signal);
        if (signal.aborted) picture.close();
        signal.throwIfAborted();
      }
      segmenter = await startSegmenter(assets, signal);
      if (signal.aborted) segmenter.close();
      signal.throwIfAborted();
      await updateMask();
      signal.throwIfAborted();
      draw();
      const manualCapture = typeof globalThis.CanvasCaptureMediaStreamTrack?.prototype.requestFrame === "function";
      [output] = canvas.captureStream(manualCapture ? 0 : frameRate).getVideoTracks();
      output.contentHint = "motion";
      output.requestFrame?.();
      schedule();
      return output;
    } catch (error) {
      dispose();
      throw error;
    }
  };
}
