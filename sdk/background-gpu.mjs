import { maskHeight, maskWidth } from "./background-segmenter.mjs";

const vertex = `#version 300 es
out vec2 uv;
void main() {
  uv = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
  gl_Position = vec4(uv * 2.0 - 1.0, 0.0, 1.0);
}`;

const fragment = code => `#version 300 es
precision highp float;
in vec2 uv;
out vec4 color;
${code}`;

const resize = fragment(`
uniform sampler2D source;
void main() {
  color = texture(source, uv);
}`);

const blur = fragment(`
uniform sampler2D source;
uniform vec2 stride;
void main() {
  color = texture(source, uv) * 0.227027;
  color += (texture(source, uv + 1.384615 * stride) + texture(source, uv - 1.384615 * stride)) * 0.316216;
  color += (texture(source, uv + 3.230769 * stride) + texture(source, uv - 3.230769 * stride)) * 0.070270;
}`);

const unpackMask = fragment(`
uniform sampler2D confidence;
void main() {
  // TensorFlow.js exports four consecutive mask values per RGBA texel.
  ivec2 pixel = ivec2(gl_FragCoord.xy);
  vec4 values = texelFetch(confidence, ivec2(pixel.x / 4, pixel.y), 0);
  color = vec4(clamp((values[pixel.x % 4] - 0.35) * 2.0, 0.0, 1.0), 0.0, 0.0, 1.0);
}`);

const composite = fragment(`
uniform sampler2D camera;
uniform sampler2D mask;
uniform sampler2D background;
uniform vec2 cover;
void main() {
  // Uploaded image rows and model rows both start at the top of the image.
  vec2 topDown = vec2(uv.x, 1.0 - uv.y);
  vec4 foreground = texture(camera, topDown);
  vec4 behind = texture(background, (topDown - 0.5) * cover + 0.5);
  foreground.a *= texture(mask, topDown).r;
  behind.a *= 1.0 - foreground.a;
  color = vec4(foreground.rgb * foreground.a + behind.rgb * behind.a, foreground.a + behind.a);
}`);

function makeProgram(gl, source, uniforms) {
  function compile(type, code) {
    const shader = gl.createShader(type);
    gl.shaderSource(shader, code);
    gl.compileShader(shader);
    return shader;
  }

  const vs = compile(gl.VERTEX_SHADER, vertex);
  const fs = compile(gl.FRAGMENT_SHADER, source);
  const program = gl.createProgram();
  gl.attachShader(program, vs);
  gl.attachShader(program, fs);
  gl.linkProgram(program);
  const linked = gl.getProgramParameter(program, gl.LINK_STATUS);
  const error = linked ? null : gl.getShaderInfoLog(vs) || gl.getShaderInfoLog(fs) || gl.getProgramInfoLog(program);
  gl.deleteShader(vs);
  gl.deleteShader(fs);
  if (!linked) throw new Error(`Camera background shaders could not be linked. ${error || ""}`);
  return { program, ...Object.fromEntries(uniforms.map(name => [name, gl.getUniformLocation(program, name)])) };
}

export async function startGpuEffects(assets, canvas, picture, portrait, onError) {
  const gl = canvas.getContext("webgl2", { antialias: false, depth: false,
    failIfMajorPerformanceCaveat: true, powerPreference: "low-power" });
  const rendererInfo = gl?.getExtension("WEBGL_debug_renderer_info");
  const renderer = gl?.getParameter(rendererInfo?.UNMASKED_RENDERER_WEBGL ?? gl.RENDERER);
  // Some browsers accept explicitly enabled software GL despite failIfMajorPerformanceCaveat.
  const software = /swiftshader|llvmpipe|softpipe|swrast|software (renderer|rasterizer)|microsoft basic render|\bwarp\b/i;
  if (!gl || software.test(renderer) ||
      !(gl.getExtension("EXT_color_buffer_float") || gl.getExtension("EXT_color_buffer_half_float"))) {
    throw new Error("Camera background effects require hardware-accelerated WebGL2 with floating-point render targets.");
  }
  canvas.addEventListener("webglcontextlost", () => onError(new Error("The camera background GPU context was lost.")));

  const tf = await import(new URL("tf.mjs", assets).href);
  tf.env().set("WEBGL_VERSION", 2);
  // TensorFlow's CPU forwarding keeps small, CPU-resident shape metadata off the GPU.
  tf.env().set("WEBGL_CPU_FORWARD", true);
  tf.setWebGLContext(2, gl);
  if (!await tf.setBackend("webgl")) throw new Error("The WebGL camera segmentation backend could not start.");
  const model = await tf.loadGraphModel(new URL("model.json", assets).href);

  const resizeProgram = makeProgram(gl, resize, ["source"]);
  const unpackProgram = makeProgram(gl, unpackMask, ["confidence"]);
  const compositeProgram = makeProgram(gl, composite, ["camera", "mask", "background", "cover"]);
  const blurProgram = picture ? null : makeProgram(gl, blur, ["source", "stride"]);
  const maxTextureSize = gl.getParameter(gl.MAX_TEXTURE_SIZE);
  const camera = makeTexture();
  const input = makeTarget(maskWidth, maskHeight);
  const mask = makeTarget(maskWidth, maskHeight);
  const background = picture ? makeTexture(picture) : null;
  const blurX = picture ? null : makeTarget();
  const blurY = picture ? null : makeTarget();
  const pictureWidth = picture?.width, pictureHeight = picture?.height;
  const vertexArray = gl.createVertexArray();
  let nextMask = 0;
  let rendered = false;

  function makeTexture(image) {
    const texture = gl.createTexture();
    gl.bindTexture(gl.TEXTURE_2D, texture);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
    if (image) upload(image);
    return texture;
  }

  function upload(image) {
    if (image.width > maxTextureSize || image.height > maxTextureSize) {
      throw new Error("The camera or background image exceeds the GPU texture size limit.");
    }
    gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, image);
  }

  function makeTarget(width, height) {
    const target = { texture: makeTexture(), framebuffer: gl.createFramebuffer(), width: 0, height: 0 };
    if (width) sizeTarget(target, width, height);
    return target;
  }

  function sizeTarget(target, width, height) {
    if (target.width === width && target.height === height) return;
    gl.bindTexture(gl.TEXTURE_2D, target.texture);
    gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, width, height, 0, gl.RGBA, gl.UNSIGNED_BYTE, null);
    gl.bindFramebuffer(gl.FRAMEBUFFER, target.framebuffer);
    gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, target.texture, 0);
    if (gl.checkFramebufferStatus(gl.FRAMEBUFFER) !== gl.FRAMEBUFFER_COMPLETE) {
      throw new Error("The camera background framebuffer is incomplete.");
    }
    target.width = width;
    target.height = height;
  }

  function bind(location, unit, texture) {
    gl.activeTexture(gl.TEXTURE0 + unit);
    gl.bindTexture(gl.TEXTURE_2D, texture);
    gl.uniform1i(location, unit);
  }

  function use(program, target) {
    gl.bindFramebuffer(gl.FRAMEBUFFER, target?.framebuffer ?? null);
    gl.viewport(0, 0, target?.width ?? canvas.width, target?.height ?? canvas.height);
    gl.disable(gl.SCISSOR_TEST);
    gl.bindVertexArray(vertexArray);
    gl.useProgram(program.program);
  }

  function draw() {
    gl.drawArrays(gl.TRIANGLES, 0, 3);
  }

  function updateMask() {
    const started = performance.now();
    use(resizeProgram, input);
    bind(resizeProgram.source, 0, camera);
    draw();
    gl.enable(gl.SCISSOR_TEST);
    const pixels = tf.tidy(() => {
      const cameraTensor = tf.tensor({ texture: input.texture, width: maskWidth, height: maskHeight,
        channels: "RGB" }, [1, maskHeight, maskWidth, 3]);
      // The model's second output channel contains foreground confidence.
      return model.predict(cameraTensor).slice([0, 0, 0, 1], [1, maskHeight, maskWidth, 1]);
    });
    try {
      const { texture, tensorRef } = pixels.dataToGPU({ customTexShape: [maskHeight, maskWidth / 4] });
      try {
        use(unpackProgram, mask);
        bind(unpackProgram.confidence, 0, texture);
        draw();
      } finally {
        tensorRef.dispose();
      }
    } finally {
      pixels.dispose();
    }
    const finished = performance.now();
    nextMask = rendered ? started + Math.max(50, (finished - started) * 2) : finished + 50;
  }

  return {
    draw(frame, width, height) {
      const resized = canvas.width !== width || canvas.height !== height;
      if (resized) {
        canvas.width = width;
        canvas.height = height;
      }
      gl.activeTexture(gl.TEXTURE0);
      gl.bindTexture(gl.TEXTURE_2D, camera);
      upload(frame);
      if (resized || performance.now() >= nextMask) updateMask();

      if (!background) {
        const w = Math.max(2, Math.round(width / 6)), h = Math.max(2, Math.round(height / 6));
        const radius = Math.max(0.6, Math.min(w, h) / (portrait ? 65 : 28)) / 1.7;
        sizeTarget(blurX, w, h);
        sizeTarget(blurY, w, h);
        use(blurProgram, blurX);
        bind(blurProgram.source, 0, camera);
        gl.uniform2f(blurProgram.stride, radius / w, 0);
        draw();
        use(blurProgram, blurY);
        bind(blurProgram.source, 0, blurX.texture);
        gl.uniform2f(blurProgram.stride, 0, radius / h);
        draw();
      }

      use(compositeProgram, null);
      bind(compositeProgram.camera, 0, camera);
      bind(compositeProgram.mask, 1, mask.texture);
      bind(compositeProgram.background, 2, background ?? blurY.texture);
      const aspect = background ? width * pictureHeight / (height * pictureWidth) : 1;
      gl.uniform2f(compositeProgram.cover, Math.min(1, aspect), Math.min(1, 1 / aspect));
      draw();
      gl.flush();
      if (gl.isContextLost()) throw new Error("The camera background GPU context was lost.");
      if ((!rendered || resized) && gl.getError() !== gl.NO_ERROR) {
        throw new Error("The camera background GPU could not draw the frame.");
      }
      rendered = true;
    },
  };
}
