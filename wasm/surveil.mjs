// BackTrack Surveil in WebAssembly: the JS wrapper over surveil-core.mjs and
// surveil-core.wasm (built by CMake with Emscripten; see wasm/README.md).
//
//   import { createSurveil } from './surveil.mjs';
//   const surveil = await createSurveil();            // or { wasmBinary } / { locateFile }
//   const model = surveil.loadModel(ggufBytes, 'surveil-drums-0.2.0');
//   const result = surveil.transcribe(model, mono, 44100, { source: 'drums' }, {
//     onProgress: (stage, fraction) => {},             // return true to cancel
//   });
//
// Calls are synchronous and run on the calling thread: run them in a worker.
// The result is Song Deck's TranscriptionBridgeResponse ({notes, model, tempo?,
// key?}) plus "kind" and "seconds". surveil.unloadModel(model) frees a model.
// Every error is a SurveilError (a cancel: one named AbortError), including
// running out of memory and an exception thrown by onProgress (its `cause`).

import createSurveilCore from './surveil-core.mjs';

export class SurveilError extends Error {
  constructor(message, cancelled = false, options = undefined) {
    super(message, options);
    this.name = cancelled ? 'AbortError' : 'SurveilError';
    this.cancelled = cancelled;
  }
}

/**
 * @param {object} [options] Passed to the Emscripten module: `wasmBinary`
 *   (an ArrayBuffer of surveil-core.wasm) or `locateFile(name)` to find it.
 */
export async function createSurveil(options = {}) {
  const core = await createSurveilCore({ ...options });
  let onProgress = null;
  let progressError = null;
  // An exception from the caller's hook must not unwind through the C++ frames: it is kept, the
  // job is cancelled the normal way (C++ cleans up), and transcribe() rethrows it as a SurveilError.
  core.surveilProgress = (stage, fraction) => {
    if (!onProgress) return false;
    try {
      return Boolean(onProgress(stage, fraction));
    } catch (e) {
      progressError ??= e;
      return true;
    }
  };

  const lastError = () => core.UTF8ToString(core._surveil_last_error());
  const fail = () => {
    const message = lastError() || 'Surveil failed';
    throw new SurveilError(message === 'cancelled' ? 'Transcription cancelled' : message, message === 'cancelled');
  };
  // The heap grows up to 2 GB; past that malloc returns 0, and writing through 0 would overwrite
  // the module's own memory.
  const alloc = (bytes, what) => {
    // (A size past 2 GB can't fit, and would wrap around in malloc's 32-bit argument.)
    const ptr = bytes < 2 ** 31 ? core._malloc(Math.max(1, bytes)) : 0;
    if (!ptr) throw new SurveilError(`out of memory: ${what} (${bytes} bytes) does not fit in the WebAssembly heap`);
    return ptr;
  };
  const withString = (text, fn) => {
    const size = core.lengthBytesUTF8(text) + 1;
    const ptr = alloc(size, 'a string');
    try {
      core.stringToUTF8(text, ptr, size);
      return fn(ptr);
    } finally {
      core._free(ptr);
    }
  };
  const info = (handle) => {
    const ptr = core._surveil_model_info(handle);
    if (!ptr) fail();
    return JSON.parse(core.UTF8ToString(ptr));
  };
  const opened = (handle) => {
    if (!handle) fail();
    try {
      return { handle, info: info(handle) };
    } catch (e) {
      core._surveil_unload(handle); // nobody else holds the handle: free the model
      throw e;
    }
  };

  return {
    version: core.UTF8ToString(core._surveil_version()),

    /** Loads a Surveil GGUF (Uint8Array or ArrayBuffer). Returns {handle, info}. */
    loadModel(bytes, id = 'model') {
      const data = bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes);
      const ptr = alloc(data.length, 'the model');
      try {
        core.HEAPU8.set(data, ptr);
        return opened(withString(String(id), (idPtr) => core._surveil_load(ptr, data.length, idPtr)));
      } finally {
        core._free(ptr);
      }
    },

    /** A placeholder model ('pitched' or 'drums') with hand-set weights, for tests. */
    loadPlaceholder(kind = 'pitched') {
      return opened(withString(kind, (k) => core._surveil_load_placeholder(k)));
    },

    unloadModel(model) {
      core._surveil_unload(model.handle);
    },

    /**
     * Transcribes mono samples (Float32Array) at sampleRate. `request` holds the
     * transcription request's fields other than the audio: source, pitch_bends,
     * context, onset_threshold, frame_threshold.
     */
    transcribe(model, samples, sampleRate, request = {}, { onProgress: progress } = {}) {
      if (!(samples instanceof Float32Array)) samples = Float32Array.from(samples);
      const ptr = alloc(samples.length * 4, 'the audio');
      onProgress = progress ?? null;
      progressError = null;
      try {
        core.HEAPF32.set(samples, ptr >>> 2);
        const out = withString(JSON.stringify(request), (req) =>
          core._surveil_transcribe(model.handle, ptr, samples.length, sampleRate, req),
        );
        if (progressError) {
          const e = progressError;
          throw new SurveilError(`onProgress threw: ${e?.message ?? e}`, false, { cause: e });
        }
        if (!out) fail();
        return JSON.parse(core.UTF8ToString(out));
      } finally {
        onProgress = null;
        progressError = null;
        core._free(ptr);
      }
    },
  };
}
