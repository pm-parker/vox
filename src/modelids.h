#pragma once

// The model a fresh install starts with, shared by the settings layer
// (Store, which must not include the engine) and the engine itself.
// tinyasr is the default when the binary was built with it; a sherpa-only
// binary has no such catalog entry and Engine::spec() falls back to its
// first entry (SenseVoice), so the stored value is safe either way.
#define VOX_DEFAULT_MODEL "tinyasr-zh"
