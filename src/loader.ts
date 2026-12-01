import path from "node:path";

/**
 * Resolves the native addon for the current platform.
 *
 * Strategy: prefer a committed prebuilt binary under
 *   prebuilds/<platform>-<arch>/bnuuy_audio.node
 * (N-API is ABI-stable, so one binary per platform+arch serves every Node and
 * Electron version). If no prebuilt is present, fall back to a cmake-js source
 * build at build/Release/bnuuy_audio.node — used during development and on any
 * platform/arch that doesn't yet ship a prebuilt.
 *
 * Returns the raw module; index.ts types it via NativeBinding.
 */
// eslint-disable-next-line @typescript-eslint/no-explicit-any
export function loadNative(): any {
  const root = path.join(__dirname, "..");
  const prebuilt = path.join(
    root,
    "prebuilds",
    `${process.platform}-${process.arch}`,
    "bnuuy_audio.node",
  );
  try {
    return require(prebuilt);
  } catch {
    // Fall through to the source build.
  }
  return require(path.join(root, "build", "Release", "bnuuy_audio.node"));
}
