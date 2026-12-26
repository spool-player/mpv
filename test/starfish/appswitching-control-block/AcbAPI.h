#pragma once

// The tests supply a window ID and do not use ACB.
enum AcbAPI_PlayState { PLAYSTATE_LOADED, PLAYSTATE_PLAYING, PLAYSTATE_PAUSED,
                        PLAYSTATE_UNLOADED };
enum { PLAYER_TYPE_MSE, SINK_TYPE_MAIN, APPSTATE_FOREGROUND };

inline long AcbAPI_create() { return 0; }
inline bool AcbAPI_initialize(...) { return false; }
inline void AcbAPI_destroy(...) {}
inline void AcbAPI_finalize(...) {}
inline int AcbAPI_setDisplayWindow(...) { return 0; }
inline int AcbAPI_setCustomDisplayWindow(...) { return 0; }
inline void AcbAPI_setSinkType(...) {}
inline void AcbAPI_setMediaId(...) {}
inline void AcbAPI_setState(...) {}
inline void AcbAPI_setMediaVideoData(...) {}
