// Ladybird exposes WorkerGlobalScope inside AudioWorklet scopes, which have no `self`, so
// Emscripten would take the worker path and throw reading self.location.
if (ENVIRONMENT_IS_AUDIO_WORKLET) ENVIRONMENT_IS_WORKER = false;
