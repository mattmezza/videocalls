# Dependency audit

Native source archives are locked by version or commit and SHA-256 in
[dependencies.lock](../scripts/dependencies.lock). Optional background effects
assets are pinned in [effects.lock](../scripts/effects.lock). See the
[SPDX inventory](sbom.spdx.json) and [redistribution notices](../licenses/).
The [upstream landscape model archive](../sdk/effects/selfie-segmentation-landscape-v1.tar.gz)
is stored in the repository and checked against its SHA-256 during the build.

| Component | Pin | Reviewed license and use |
| --- | --- | --- |
| libre | 4.13.0 | BSD-3-Clause. Linux reactor, HTTPS/WSS, UDP, STUN and DTLS adapter. SIP, RTMP, BFCP, PCP and libre media are disabled. [Source](https://github.com/baresip/re/tree/v4.13.0) |
| OpenSSL | 3.5.10 | Apache-2.0 and the notices in the upstream license. TLS and DTLS, certificate fingerprints, HMAC and SRTP key export. Production builds disable dynamic engines/modules. [License](https://openssl-library.org/source/license/index.html) |
| libSRTP | 2.8.1 | BSD-3-Clause. The OpenSSL backend provides SRTP/SRTCP. The selected WebRTC profile is AES128-CM with an 80-bit HMAC-SHA1 tag. [Source](https://github.com/cisco/libsrtp/tree/v2.8.1) |
| coturn | 4.8.0 | BSD-3-Clause, MIT for khash and ACME code, and the bundled libtelnet public-domain dedication. The worker uses libevent and OpenSSL. SQL, Redis, MongoDB, Prometheus, systemd and SCTP integrations are excluded at compile time. [Source](https://github.com/coturn/coturn/tree/4.8.0) |
| libevent | 2.1.13-stable | BSD-3-Clause with upstream component notices, including BSD-2-Clause, MIT and ISC. The relay links event core, extra, threads, and OpenSSL. [Source](https://github.com/libevent/libevent/tree/release-2.1.13-stable) |
| cJSON | 1.7.19 | MIT, compiled with a bounded nesting depth. [Source](https://github.com/DaveGamble/cJSON/tree/v1.7.19) |
| SQLite | 3.54.0 | Public-domain dedication. Compiled from the amalgamation with extension loading removed. [License](https://sqlite.org/copyright.html) |
| musl | 1.2.5-r24 in Alpine 3.23 | MIT with notices in the upstream COPYRIGHT. The OCI binary links the C runtime and startup objects. [Source](https://musl.libc.org/releases/) |
| LLVM compiler-rt | 21.1.2-r0 in Alpine 3.23 | Apache-2.0 with LLVM exception. Static startup objects and compiler builtins. [License](https://github.com/llvm/llvm-project/blob/llvmorg-21.1.2/compiler-rt/LICENSE.TXT) |
| TensorFlow.js browser ESM | 4.22.0 | Apache-2.0. Graph model inference with WebGL and JavaScript CPU backends. The browser bundle source map lists long (Apache-2.0) and seedrandom (MIT) as its bundled non-TensorFlow dependencies. [Notices](../licenses/background-effects.txt) |
| TensorFlow.js WebAssembly backend | 4.22.0 | Apache-2.0. Single-threaded SIMD inference using XNNPACK, linked with permissively licensed runtime libraries. The [upstream build pins](https://github.com/tensorflow/tfjs/blob/5f8c90682cb59baff9b948028371dbbc85119243/WORKSPACE) and [notices](../licenses/background-effects.txt) cover the bundled components. |
| MediaPipe Selfie Segmentation landscape graph | 1 | Apache-2.0. TensorFlow.js graph and weights for on-device person masks. [Model card](https://storage.googleapis.com/mediapipe-assets/Model%20Card%20MediaPipe%20Selfie%20Segmentation.pdf) |

The native development build uses the host C runtime and OpenSSL. The
release build uses musl, compiler-rt, and statically linked application
dependencies. The OCI build checks the link map for GNU runtime libraries
and startup objects.
Operators provide the CA bundle for outbound certificate verification in
OCI deployments that use split roles or webhooks. Playwright, Python,
CMake, npm and other
tooling stay on the build or load-generation machine. OpenSSL build-time
Perl utilities and coturn database drivers run outside the runtime.

The initial transport spike selected libre for asynchronous I/O and
protocol primitives and libSRTP for secure media. Libre's ICE agent is
full ICE. The application combines libre's STUN parser and authenticated
responses with a small server-side ICE Lite adapter. BUNDLE lets the
browser use one UDP allocation and one DTLS association for all slots.
Coturn's upstream entry point is linked into the executable and invoked
after exec to isolate signal handlers and TURN reactor state. A handful of
coturn symbols are namespaced at compile time to avoid collisions with
libre. This integrates the audited upstream TURN implementation without
an external relay executable.

## Android camera blur

The Android SDK uses the Apache-2.0 LiteRT runtime and GPU accelerator,
both pinned to 2.3.0. The accelerator runs the MediaPipe Selfie Segmenter
square model with OpenGL buffers for the model's input and output.
[LiteRT source and license](https://github.com/google-ai-edge/LiteRT/tree/v2.3.0)

The Android SDK bundles the float16 model at version 1. The included
[model notice](../sdk/android/src/main/assets/videocalls/NOTICE.txt) records
its source, SHA-256, and Apache-2.0 attribution.
