export const maskWidth = 256;
export const maskHeight = 144;

export async function loadSegmenter(assets, canvas, signal) {
  const tf = await import(new URL("tf.mjs", assets).href);
  signal?.throwIfAborted();
  if (typeof WorkerGlobalScope !== "undefined" && self instanceof WorkerGlobalScope) {
    let wasm = false;
    try {
      // The pinned UMD backend registers against this worker's TFJS instance.
      self.tf = { ...tf };
      await import(new URL("tf-backend-wasm.mjs", assets).href);
      if (await tf.env().getAsync("WASM_HAS_SIMD_SUPPORT")) {
        tf.env().set("WASM_HAS_MULTITHREAD_SUPPORT", false);
        self.tf.wasm.setWasmPaths(assets.href);
        wasm = await tf.setBackend("wasm");
      }
    } catch {
      // Hosts can use the existing WebGL or JS backend if WASM is unavailable.
    } finally {
      delete self.tf;
    }
    if (!wasm && tf.findBackendFactory("wasm")) tf.removeBackend("wasm");
  }
  await tf.ready();
  signal?.throwIfAborted();
  const model = await tf.loadGraphModel(new URL("model.json", assets).href, { requestInit: { signal } });
  if (signal?.aborted) {
    model.dispose();
    signal.throwIfAborted();
  }

  canvas.width = maskWidth;
  canvas.height = maskHeight;
  const context = canvas.getContext("2d", { willReadFrequently: tf.getBackend() !== "webgl" });
  if (!context) {
    model.dispose();
    throw new Error("The camera mask canvas could not be opened.");
  }

  return {
    async mask(frame) {
      context.drawImage(frame, 0, 0, maskWidth, maskHeight);
      const person = tf.tidy(() => {
        const pixels = tf.browser.fromPixels(canvas).toFloat().div(255).expandDims(0);
        // The second channel is foreground confidence.
        return model.predict(pixels).slice([0, 0, 0, 1], [1, maskHeight, maskWidth, 1]);
      });
      try {
        const values = await person.data();
        const rgba = new Uint8ClampedArray(values.length * 4);
        for (let i = 0; i < values.length; i++) rgba[i * 4 + 3] = (values[i] - 0.35) * 510;
        return rgba;
      } finally {
        person.dispose();
      }
    },
    close: () => model.dispose(),
  };
}

if (typeof WorkerGlobalScope !== "undefined" && self instanceof WorkerGlobalScope) {
  let segmenter;
  self.onmessage = async ({ data: { assets, frame } }) => {
    try {
      if (assets) {
        segmenter = await loadSegmenter(new URL(assets), new OffscreenCanvas(maskWidth, maskHeight));
        self.postMessage({});
      } else {
        const mask = await segmenter.mask(frame);
        self.postMessage({ mask }, [mask.buffer]);
      }
    } catch (error) {
      self.postMessage({ error: error.message || "Camera segmentation failed." });
    } finally {
      frame?.close();
    }
  };
}
