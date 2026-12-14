import { execFileSync } from "node:child_process";
import { copyFile, cp, mkdir, readFile, rm, writeFile } from "node:fs/promises";
import path from "node:path";
import { fileURLToPath } from "node:url";
import MarkdownIt from "markdown-it";

const repo = fileURLToPath(new URL("../", import.meta.url));
const output = path.join(repo, "dist/site");
const github = "https://github.com/mattmezza/videocalls";
const site = new URL(process.env.SITE_URL || "https://matteo.merola.co/videocalls/");
site.pathname = site.pathname.replace(/\/?$/, "/");

const guides = new Map([
  ["", "Overview"],
  ["deployment", "Deployment"],
  ["chat-integration", "Chat integration"],
  ["sdk", "Browser SDK"],
  ["api", "Control API"],
  ["transport", "Transport and security"],
  ["validation", "Validation and capacity"],
  ["dependencies", "Dependency audit"],
  ["release-notes", "Release notes"],
]);

const markdown = new MarkdownIt();
const escape = value => markdown.utils.escapeHtml(value);

function docLink(href, root) {
  const match = /^([\w-]+)\.md(#.*)?$/.exec(href);
  if (match && guides.has(match[1])) return `${root}docs/${match[1]}/${match[2] || ""}`;
  if (href.startsWith("../")) {
    const file = href.slice(3);
    const view = file.endsWith("/") ? "tree" : "blob";
    return `${github}/${view}/main/${file}`;
  }
  if (/^(measurements\/|sbom\.spdx\.json$)/.test(href)) return `${root}docs/${href}`;
  return href;
}

markdown.renderer.rules.link_open = (tokens, index, options, env, renderer) => {
  const token = tokens[index];
  token.attrSet("href", docLink(token.attrGet("href"), env.root));
  return renderer.renderToken(tokens, index, options);
};

const fence = markdown.renderer.rules.fence;
markdown.renderer.rules.fence = (tokens, index, options, env, renderer) => {
  const rendered = fence(tokens, index, options, env, renderer);
  return `<div class="code-block"><button class="copy" type="button">Copy</button>${rendered}</div>`;
};
markdown.renderer.rules.table_open = () => '<div class="table-scroll" tabindex="0" role="region" aria-label="Data table"><table>';
markdown.renderer.rules.table_close = () => "</table></div>";

function renderDoc(source, root, slug) {
  const env = { root };
  const tokens = markdown.parse(source, env);
  const headings = [];
  const usedIds = new Set();
  let title = guides.get(slug);
  for (let index = 0; index < tokens.length; index++) {
    const token = tokens[index];
    if (token.type !== "heading_open") continue;
    const label = tokens[index + 1].content;
    if (token.tag === "h1") {
      title = label;
      continue;
    }
    const base = label.toLowerCase().replace(/[^\p{L}\p{N} -]/gu, "").trim().replace(/ +/g, "-");
    let id = base;
    for (let suffix = 2; usedIds.has(id); suffix++) id = `${base}-${suffix}`;
    usedIds.add(id);
    token.attrSet("id", id);
    if (token.tag === "h2") headings.push({ label, id });
  }
  const current = value => slug === value ? ' aria-current="page"' : "";
  return {
    title,
    body: `<div class="docs-layout wrap">
  <aside class="docs-sidebar">
    <nav aria-label="Documentation">
      <p class="nav-label">Documentation</p>
      ${[...guides].map(([key, label]) => `<a href="${root}docs/${key ? `${key}/` : ""}"${current(key)}>${escape(label)}</a>`).join("\n      ")}
    </nav>
  </aside>
  <article class="prose">${markdown.renderer.render(tokens, markdown.options, env)}</article>
  <aside class="doc-toc">
    <nav aria-label="On this page">
      <p class="nav-label">On this page</p>
      ${headings.map(({ id, label }) => `<a href="#${escape(id)}">${escape(label)}</a>`).join("\n      ")}
    </nav>
  </aside>
</div>`,
  };
}

function layout({ root, route, section, title, description, body }) {
  const current = value => section === value ? ' aria-current="page"' : "";
  const canonical = escape(new URL(route, site).href);
  return `<!doctype html>
<html lang="en">
<head>
  <meta charset="utf-8">
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <title>${escape(title)}</title>
  <meta name="description" content="${escape(description)}">
  <meta name="theme-color" content="#f7f7fa">
  <meta property="og:title" content="${escape(title)}">
  <meta property="og:description" content="${escape(description)}">
  <meta property="og:url" content="${canonical}">
  <meta property="og:image" content="${escape(new URL("assets/banner.webp", site).href)}">
  <meta property="og:image:width" content="1280">
  <meta property="og:image:height" content="640">
  <meta property="og:image:alt" content="Videocalls · Self-hosted video calls">
  <meta name="twitter:card" content="summary_large_image">
  <link rel="canonical" href="${canonical}">
  <link rel="icon" href="${root}assets/favicon.png" type="image/png">
  <link rel="stylesheet" href="${root}assets/style.css">
  <script type="module" src="${root}assets/site.mjs"></script>
  ${section === "demo" ? `<script type="module" src="${root}assets/demo.mjs"></script>` : ""}
</head>
<body>
  <a class="skip-link" href="#main">Skip to content</a>
  <header class="site-header">
    <div class="header-inner wrap">
      <a href="${root}" class="brand"><span class="mark" aria-hidden="true"></span> videocalls</a>
      <nav class="site-nav" aria-label="Main navigation">
        <a href="${root}docs/"${current("docs")}>Docs</a>
        <a href="${root}demo/"${current("demo")}>Demo</a>
        <a class="github-link" href="${github}">GitHub <span aria-hidden="true">↗</span></a>
      </nav>
    </div>
  </header>
  <main id="main">${body}</main>
  <footer class="site-footer">
    <div class="footer-inner wrap">
      <a href="${root}" class="brand"><span class="mark small" aria-hidden="true"></span> videocalls</a>
      <div><a href="${root}docs/">Docs</a><a href="${root}demo/">Demo</a><a href="${github}/blob/main/LICENSE">License</a><a href="${github}">GitHub <span aria-hidden="true">↗</span></a></div>
    </div>
  </footer>
</body>
</html>
`;
}

async function writePage(route, page) {
  const directory = path.join(output, route);
  await mkdir(directory, { recursive: true });
  await writeFile(path.join(directory, "index.html"), layout({ ...page, route }));
}

execFileSync("sh", ["scripts/fetch-deps.sh", "build/site-deps", "scripts/effects.lock"], { cwd: repo, stdio: "inherit" });
await rm(output, { recursive: true, force: true });
await mkdir(path.join(output, "assets/effects"), { recursive: true });
await Promise.all([
  ...[
    ["site/style.css", "style.css"],
    ["site/site.mjs", "site.mjs"],
    ["site/demo.mjs", "demo.mjs"],
    ["demo/background-controls.mjs", "background-controls.mjs"],
    ["sdk/videocalls.mjs", "videocalls.mjs"],
    ["sdk/videocalls.d.ts", "videocalls.d.mts"],
    ["sdk/background-effects.mjs", "background-effects.mjs"],
    ["sdk/background-effects.d.ts", "background-effects.d.mts"],
    ["sdk/background-segmenter.mjs", "background-segmenter.mjs"],
    ["sdk/background-gpu.mjs", "background-gpu.mjs"],
    ["build/site-deps/tfjs/tf.fesm.min.js", "effects/tf.mjs"],
    ["build/site-deps/tfjs-wasm/tf-backend-wasm.es2017.min.js", "effects/tf-backend-wasm.mjs"],
    ["build/site-deps/tfjs-wasm/tfjs-backend-wasm-simd.wasm", "effects/tfjs-backend-wasm-simd.wasm"],
    ["build/site-deps/selfie-landscape/model.json", "effects/model.json"],
    ["build/site-deps/selfie-landscape/group1-shard1of1.bin", "effects/group1-shard1of1.bin"],
    ["licenses/background-effects.txt", "effects/LICENSE.txt"],
    ["docs/banner.webp", "banner.webp"],
    ["site/assets/sample.webp", "sample.webp"],
    ["site/assets/portraits.webp", "portraits.webp"],
    ["site/assets/favicon.png", "favicon.png"],
    ["node_modules/@fontsource-variable/geist/files/geist-latin-wght-normal.woff2", "geist.woff2"],
    ["node_modules/@fontsource-variable/geist/LICENSE", "Geist-LICENSE.txt"],
  ].map(([source, dest]) => copyFile(path.join(repo, source), path.join(output, "assets", dest))),
  writeFile(path.join(output, ".nojekyll"), ""),
]);

await writePage("", {
  root: "./", section: "home", title: "Videocalls — Self-hosted WebRTC calls",
  description: "Add voice, video, and screen sharing to your chat app with a self-hosted WebRTC media server and browser SDK.",
  body: await readFile(path.join(repo, "site/home.html"), "utf8"),
});
await writePage("demo/", {
  root: "../", section: "demo", title: "Browser demo — Videocalls",
  description: "Try a WebRTC call with camera background blur, custom images, and screen sharing in your browser.",
  body: await readFile(path.join(repo, "site/demo.html"), "utf8"),
});
for (const [slug, label] of guides) {
  const root = slug ? "../../" : "../";
  const filename = slug ? `docs/${slug}.md` : "site/docs.md";
  const { title, body } = renderDoc(await readFile(path.join(repo, filename), "utf8"), root, slug);
  await writePage(slug ? `docs/${slug}/` : "docs/", {
    root, section: "docs", title: `${title} — Videocalls`,
    description: slug ? `${label} guide for Videocalls.` : "Get started with the Videocalls server, browser SDK, and control API.",
    body,
  });
}
await Promise.all([
  cp(path.join(repo, "docs/measurements"), path.join(output, "docs/measurements"), { recursive: true }),
  copyFile(path.join(repo, "docs/sbom.spdx.json"), path.join(output, "docs/sbom.spdx.json")),
]);
console.log("Built the Videocalls site in dist/site");
