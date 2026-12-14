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

function effectWorker(signal, onError) {
  // The worker entry point must be same-origin, even if the SDK modules have CORS headers.
  const bootstrap = workerUrl.origin === location.origin ? null : URL.createObjectURL(new Blob([
    `import ${JSON.stringify(workerUrl.href)};`,
  ], { type: "text/javascript" }));
  let worker;
  try {
    worker = new Worker(bootstrap || workerUrl, { type: "module" });
  } catch (error) {
    if (bootstrap) URL.revokeObjectURL(bootstrap);
    throw error;
  }
  let pending, failure;

  function close(error) {
    if (failure) return;
    failure = error;
    worker.terminate();
    if (bootstrap) URL.revokeObjectURL(bootstrap);
    pending?.reject(failure);
    pending = null;
    signal.removeEventListener("abort", abort);
  }

  function fail(error) {
    const idle = !pending && !failure;
    close(error);
    if (idle) onError?.(error);
  }

  const abort = () => close(signal.reason);
  signal.addEventListener("abort", abort, { once: true });
  worker.onmessage = ({ data }) => {
    if (data.fatal) return fail(new Error(data.error));
    const request = pending;
    pending = null;
    if (data.error) request?.reject(new Error(data.error));
    else request?.resolve(data.mask);
  };
  worker.onerror = () => fail(new Error("The camera background worker failed."));
  worker.onmessageerror = worker.onerror;

  return {
    request(message, transfer = []) {
      if (failure) throw failure;
      return new Promise((resolve, reject) => {
        worker.postMessage(message, transfer);
        pending = { resolve, reject };
      });
    },
    close: () => close(new Error("The camera background worker was stopped.")),
  };
}

async function workerSegmenter(assets, signal) {
  const input = document.createElement("canvas");
  input.width = maskWidth;
  input.height = maskHeight;
  const context = input.getContext("2d");
  if (!context) throw new Error("The camera mask canvas could not be opened.");
  const worker = effectWorker(signal);

  try {
    await worker.request({ assets: assets.href });
    return {
      async mask(source) {
        context.drawImage(source, 0, 0, maskWidth, maskHeight);
        const frame = await createImageBitmap(input);
        try {
          signal.throwIfAborted();
          return await worker.request({ frame }, [frame]);
        } finally {
          frame.close();
        }
      },
      close: worker.close,
    };
  } catch (error) {
    worker.close();
    throw error;
  }
}

function frameSize(source) {
  const { videoWidth, videoHeight } = source;
  if (!videoWidth || !videoHeight) throw new Error("The camera has no video frames.");
  const scale = Math.min(1, 960 / Math.max(videoWidth, videoHeight), 540 / Math.min(videoWidth, videoHeight));
  return { width: Math.max(2, Math.round(videoWidth * scale / 2) * 2),
    height: Math.max(2, Math.round(videoHeight * scale / 2) * 2) };
}

async function gpuRenderer(assets, source, picture, portrait, signal, onError) {
  const canvas = document.createElement("canvas");
  if (typeof Worker !== "function" || typeof canvas.transferControlToOffscreen !== "function") {
    throw new Error("Camera background effects require worker WebGL2 rendering for GPU acceleration.");
  }
  const { width, height } = frameSize(source);
  canvas.width = width;
  canvas.height = height;
  const offscreen = canvas.transferControlToOffscreen();
  const worker = effectWorker(signal, onError);

  try {
    await worker.request({ assets: assets.href, canvas: offscreen, picture, portrait }, [offscreen]);
    return {
      canvas,
      async draw() {
        const size = frameSize(source);
        const frame = await createImageBitmap(source);
        try {
          signal.throwIfAborted();
          await worker.request({ ...size, frame }, [frame]);
        } finally {
          frame.close();
        }
      },
      close: worker.close,
    };
  } catch (error) {
    worker.close();
    throw error;
  }
}

async function startSegmenter(assets, signal) {
  if (typeof Worker === "function" && typeof OffscreenCanvas === "function") {
    try {
      return await workerSegmenter(assets, signal);
    } catch {
      signal.throwIfAborted();
    }
  }
  return loadSegmenter(assets, document.createElement("canvas"), signal);
}

async function canvasRenderer(assets, source, picture, portrait, signal, onError) {
  const canvas = document.createElement("canvas");
  const context = canvas.getContext("2d");
  const mask = document.createElement("canvas");
  mask.width = maskWidth;
  mask.height = maskHeight;
  const maskContext = mask.getContext("2d");
  const blur = document.createElement("canvas");
  const blurContext = blur.getContext("2d");
  if (!context || !maskContext || !blurContext) throw new Error("The camera background canvas could not be opened.");
  const segmenter = await startSegmenter(assets, signal);
  let nextMask = 0, blurPadding = 0;
  let segmenting = false, stopped = false;

  async function updateMask() {
    segmenting = true;
    const started = performance.now();
    try {
      const pixels = await segmenter.mask(source);
      if (stopped || signal.aborted) return;
      maskContext.putImageData(new ImageData(pixels, maskWidth, maskHeight), 0, 0);
      // Limit segmentation to 20 Hz and yield more time to capture/encode on slow devices.
      nextMask = started + Math.max(50, (performance.now() - started) * 2);
    } finally {
      segmenting = false;
    }
  }

  function close() {
    stopped = true;
    segmenter.close();
  }

  try {
    signal.throwIfAborted();
    await updateMask();
  } catch (error) {
    close();
    throw error;
  }

  return {
    canvas,
    draw(now) {
      const { width, height } = frameSize(source);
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
      if (!segmenting && now >= nextMask) updateMask().catch(onError);
    },
    close,
  };
}

export function createBackgroundProcessor({ mode, image, strength = "standard", assetsUrl, acceleration = "auto" } = {}) {
  if (mode !== "blur" && mode !== "image") throw new TypeError("Expected a blur or image background");
  if (mode === "image" && !image) throw new TypeError("A background image is required");
  if (acceleration !== "auto" && acceleration !== "gpu" && acceleration !== "cpu") {
    throw new TypeError("Expected auto, gpu, or cpu background acceleration");
  }
  const assets = new URL(assetsUrl || "./effects/", import.meta.url);
  if (!assets.pathname.endsWith("/")) assets.pathname += "/";

  return async (track, { signal, onError }) => {
    signal.throwIfAborted();
    if (!supportsBackgroundEffects()) throw new Error("Camera background effects are unavailable in this browser.");
    const source = document.createElement("video");
    source.muted = source.playsInline = true;
    const portrait = strength === "portrait";
    let renderer, picture, output, callback, timer;
    let nextFrame = 0, lastMediaTime = -1;
    let stopped = false, active = false;

    function dispose() {
      if (stopped) return;
      stopped = true;
      signal.removeEventListener("abort", dispose);
      if (callback !== undefined) source.cancelVideoFrameCallback(callback);
      clearTimeout(timer);
      output?.stop();
      renderer?.close();
      picture?.close();
      source.pause();
      source.srcObject = null;
    }

    function fail(error) {
      if (stopped || !active) return;
      dispose();
      onError(error);
    }

    async function render(now, metadata) {
      if (stopped) return;
      try {
        const mediaTime = metadata?.mediaTime ?? source.currentTime;
        if (mediaTime !== lastMediaTime && now >= nextFrame - 3) {
          output.requestFrame?.();
          await renderer.draw(now);
          nextFrame = Math.max(now, nextFrame + 1000 / frameRate);
          lastMediaTime = mediaTime;
        }
        if (!stopped) schedule();
      } catch (error) {
        fail(error);
      }
    }

    function schedule() {
      if (source.requestVideoFrameCallback) callback = source.requestVideoFrameCallback(render);
      else timer = setTimeout(() => render(performance.now()), 1000 / frameRate);
    }

    async function activate(startRenderer) {
      const candidate = await startRenderer(assets, source, picture, portrait, signal, fail);
      if (signal.aborted) candidate.close();
      signal.throwIfAborted();
      renderer = candidate;
      const manualCapture = typeof globalThis.CanvasCaptureMediaStreamTrack?.prototype.requestFrame === "function";
      [output] = renderer.canvas.captureStream(manualCapture ? 0 : frameRate).getVideoTracks();
      output.contentHint = "motion";
      output.requestFrame?.();
      await renderer.draw(performance.now());
      signal.throwIfAborted();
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
      if (acceleration !== "cpu") {
        try {
          await activate(gpuRenderer);
          picture?.close();
          picture = null;
        } catch (error) {
          signal.throwIfAborted();
          if (acceleration === "gpu") throw error;
          output?.stop();
          renderer?.close();
          output = renderer = null;
        }
      }
      if (!renderer) await activate(canvasRenderer);
      active = true;
      schedule();
      return output;
    } catch (error) {
      dispose();
      throw error;
    }
  };
}
