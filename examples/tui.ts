import blessed from "blessed";
import { AudioCapture, type AudioSource } from "../src/index.js";
import { Recorder } from "./recorder.js";

/**
 * Phase A1 demo TUI: lists PipeWire application audio sources, lets you toggle
 * which to tap (non-invasive), and records the mix to recording-<n>.wav.
 */
function main(): void {
  const capture = new AudioCapture();

  let sources: AudioSource[] = [];
  const selected = new Set<string>();
  let recorder: Recorder | null = null;
  let recordingIndex = 0;

  const screen = blessed.screen({
    smartCSR: true,
    title: "Bnuuy Audio Capture",
  });

  blessed.text({
    parent: screen,
    top: 0,
    left: 1,
    content: "Bnuuy selective app-audio capture (PipeWire). Toggle sources, then record.",
    style: { fg: "cyan" },
  });

  const list = blessed.list({
    parent: screen,
    top: 2,
    left: 0,
    width: "100%",
    height: "75%",
    label: " Audio Sources — [space] toggle tap ",
    tags: true,
    keys: true,
    vi: true,
    mouse: true,
    border: { type: "line" },
    style: {
      border: { fg: "blue" },
      selected: { bg: "blue", fg: "white" },
      item: { fg: "white" },
    },
    items: ["(waiting for sources…)"],
  });

  const status = blessed.text({
    parent: screen,
    bottom: 1,
    left: 1,
    height: 1,
    content: "",
    style: { fg: "yellow" },
  });

  blessed.text({
    parent: screen,
    bottom: 0,
    left: 1,
    content: "↑/↓ move · [space] toggle · [r] record · [s] stop · [q] quit",
    style: { fg: "gray" },
  });

  function setStatus(msg: string): void {
    status.setContent(msg);
    screen.render();
  }

  function renderList(): void {
    if (sources.length === 0) {
      list.setItems(["(no application audio sources — play something in an app)"]);
    } else {
      list.setItems(
        sources.map(
          (s) =>
            (selected.has(s.id) ? "{green-fg}[x]{/} " : "[ ] ") +
            `${s.name}${s.pid ? ` (pid:${s.pid})` : ""}`,
        ),
      );
    }
    screen.render();
  }

  function toggleCurrent(): void {
    const idx = (list as unknown as { selected: number }).selected;
    const src = sources[idx];
    if (!src) return;
    if (selected.has(src.id)) selected.delete(src.id);
    else selected.add(src.id);
    capture.setSelected([...selected]);
    renderList();
    setStatus(`Tapped sources: ${selected.size}`);
  }

  function startRecording(): void {
    if (recorder) {
      setStatus("Already recording.");
      return;
    }
    if (selected.size === 0) {
      setStatus("Select at least one source first.");
      return;
    }
    recordingIndex += 1;
    recorder = new Recorder(2, 48000);
    recorder.start();
    setStatus(`● Recording to recording-${recordingIndex}.wav (tap ${selected.size} source(s))`);
  }

  function stopRecording(): void {
    if (!recorder) {
      setStatus("Not recording.");
      return;
    }
    const path = `recording-${recordingIndex}.wav`;
    recorder.stopAndWrite(path);
    recorder = null;
    setStatus(`Saved ${path}`);
  }

  function finish(): void {
    if (recorder) stopRecording();
    capture.stop();
    screen.destroy();
    process.exit(0);
  }

  // --- wire capture events ---
  capture.on("data", (frame) => {
    if (recorder) recorder.append(frame.sourceId, frame.samples, frame.channels, frame.sampleRate);
  });
  capture.on("sources", (next) => {
    sources = next;
    // Drop selections that no longer exist.
    const ids = new Set(next.map((s) => s.id));
    for (const id of [...selected]) if (!ids.has(id)) selected.delete(id);
    capture.setSelected([...selected]);
    renderList();
  });
  capture.on("error", (err) => {
    setStatus(`Error: ${err.message}`);
  });

  // --- key bindings ---
  list.focus();
  list.key(["space"], () => toggleCurrent());
  screen.key(["r"], () => startRecording());
  screen.key(["s"], () => stopRecording());
  screen.key(["q", "C-c"], () => finish());

  if (!capture.start()) {
    screen.destroy();
    console.error("Failed to connect to PipeWire. Is a PipeWire session running?");
    process.exit(1);
  }

  setStatus("Connected to PipeWire. Play audio in an app to see sources.");
  renderList();
}

main();
