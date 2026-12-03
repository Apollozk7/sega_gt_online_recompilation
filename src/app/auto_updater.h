#pragma once

namespace sgt::host
{

// Finishes a previous self-update by waiting for the old process (if provided) and
// deleting the superseded executable plus any leftover temp files.
#ifdef _WIN32
void finish_pending_update_cleanup(int argc, wchar_t** argv);
#else
void finish_pending_update_cleanup(int argc, char** argv);
#endif

// Checks GitHub Releases on a background thread when the launcher starts.
// If a newer version is available, prompts the player to download, verify, launch,
// and automatically remove the old executable.
void start_background_update_check();

// Signals any active background update check to stop cleanly on exit.
void stop_background_update_check();

} // namespace sgt::host
