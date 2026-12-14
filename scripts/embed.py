import pathlib
import sys

output = pathlib.Path(sys.argv[1])
files = [pathlib.Path(name) for name in sys.argv[2:]]
names = [
    ("/", "text/html; charset=utf-8"),
    ("/demo.mjs", "text/javascript; charset=utf-8"),
    ("/sdk/v1/call.css", "text/css; charset=utf-8"),
    ("/sdk/v1/videocalls.mjs", "text/javascript; charset=utf-8"),
    ("/sdk/v1/videocalls.d.ts", "text/plain; charset=utf-8"),
    ("/sdk/v1/background-effects.mjs", "text/javascript; charset=utf-8"),
    ("/sdk/v1/background-effects.d.ts", "text/plain; charset=utf-8"),
    ("/background-controls.mjs", "text/javascript; charset=utf-8"),
    ("/sdk/v1/effects/LICENSE.txt", "text/plain; charset=utf-8"),
    ("/sdk/v1/background-segmenter.mjs", "text/javascript; charset=utf-8"),
    ("/sdk/v1/background-gpu.mjs", "text/javascript; charset=utf-8"),
    ("/sdk/v1/effects/tf.mjs", "text/javascript; charset=utf-8"),
    ("/sdk/v1/effects/model.json", "application/json"),
    ("/sdk/v1/effects/group1-shard1of1.bin", "application/octet-stream"),
    ("/sdk/v1/effects/tf-backend-wasm.mjs", "text/javascript; charset=utf-8"),
    ("/sdk/v1/effects/tfjs-backend-wasm-simd.wasm", "application/wasm"),
]
assets = [(path, mime, file.read_bytes()) for (path, mime), file in zip(names, files, strict=True)]
source = files[3].read_bytes().replace(b"export function ", b"function ").replace(b"export async function ", b"async function ")
bundle = (b"(() => {\n'use strict';\n" + source +
          b"\nwindow.Videocalls = { createVideocalls, mount, preflight, preview };\n})();\n")
assets.append(("/sdk/v1/videocalls.js", "text/javascript; charset=utf-8", bundle))
with output.open("w") as out:
    out.write('#include "assets.h"\n')
    for i, (_, _, data) in enumerate(assets):
        out.write(f"static const unsigned char asset_{i}[] = {{\n")
        for offset in range(0, len(data), 24):
            out.write("  " + ", ".join(str(b) for b in data[offset:offset + 24]) + ",\n")
        out.write("};\n")
    out.write("const struct vc_asset vc_assets[] = {\n")
    for i, (path, mime, _) in enumerate(assets):
        out.write(f'  {{"{path}", "{mime}", asset_{i}, sizeof(asset_{i})}},\n')
        if path.endswith(".d.ts"):
            out.write(f'  {{"{path[:-3]}.mts", "{mime}", asset_{i}, sizeof(asset_{i})}},\n')
    out.write("  {0}\n};\n")
