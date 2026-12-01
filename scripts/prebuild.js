#!/usr/bin/env node
// Copies the cmake-js-built addon into prebuilds/<platform>-<arch>/ so the runtime
// loader (src/loader.ts) can pick a committed, platform-specific prebuilt.
// N-API is ABI-stable, so one binary per platform+arch serves every Node/Electron.
const fs = require("node:fs");
const path = require("node:path");

const triplet = `${process.platform}-${process.arch}`;
const dir = path.join("prebuilds", triplet);
fs.mkdirSync(dir, { recursive: true });
fs.copyFileSync(
  path.join("build", "Release", "bnuuy_audio.node"),
  path.join(dir, "bnuuy_audio.node"),
);
console.log(`prebuilt → ${path.join(dir, "bnuuy_audio.node")}`);
