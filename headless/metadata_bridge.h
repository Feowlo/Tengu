#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    EDEN_METADATA_TITLE = 1,
    EDEN_METADATA_COVER = 2,
};

// Cached for this process; restart after replacing setup files. Empty means ready.
const char* eden_startup_error(void);
uint64_t eden_game_title_id(const char* rom_path);

int eden_extract_game_metadata(const char* rom_path, const char* keys_dir,
                               const char* cover_tga_path, char* title,
                               size_t title_capacity);

// A cover in a picture file's bytes (PNG or JPEG, as a download source sends it) as the TGA the
// launcher draws, at most 512 pixels a side. Nonzero when it was written.
int eden_write_cover_tga(const unsigned char* encoded, size_t size, const char* cover_tga_path);

// A picture file's bytes (PNG, JPEG or WebP) as RGBA, top row first (free it with eden_free_picture);
// NULL when it cannot be read or is more than max_side pixels a side (4096 at most), which is looked at before it is
// decoded. For a game's background art (background_art.h).
unsigned char* eden_decode_picture(const unsigned char* encoded, size_t size, int max_side, int* width, int* height);
void eden_free_picture(unsigned char* rgba);

// The languages the game declares in its own control data (NACP flags: bit n is NS
// ApplicationLanguage n), or 0 when they cannot be read.
uint32_t eden_game_supported_languages(const char* rom_path, const char* keys_dir);
// The language the game will use when the player chose `chosen` (an index of Eden's
// Settings::Language): its closest supported language in the console's fallback order, read from
// its update's control data when the last eden_scan_addons found one, else from its own; `chosen`
// itself when the game's languages are unknown.
int eden_game_language(const char* rom_path, const char* keys_dir, uint64_t title_id, int chosen);

// The game file's own version as it shows it ("3.2.0"): a NUP's newest update's, else its base
// game's; an NSP's or XCI's control data's. Empty (and 0 returned) when it cannot be read. An update
// in the updates folder is not counted (eden_game_addons).
int eden_game_version(const char* rom_path, const char* keys_dir, char* version, size_t capacity);

// Update and DLC files (NSP or XCI, any depth) in updates_dir, read with the provider that also
// applies them to a running game. Replaces the previous scan; eden_game_addons queries it.
void eden_scan_addons(const char* updates_dir, const char* keys_dir);
// The update and DLC files of a game in updates_dir (NSP or XCI, any depth), by the title IDs
// they hold: each one's full path is handed to found. Returns how many there were.
typedef void (*eden_found_file)(void* user, const char* path);
int eden_game_addon_files(uint64_t title_id, const char* updates_dir, const char* keys_dir, eden_found_file found,
                          void* user);
// What game files hold, for the launcher's game versions (game_versions.h): every NSP and XCI at
// `path` (a file, or a folder read to any depth) is opened as the running game's own contents are (so is a .nup file
// given by its own path when it holds several updates: content_facts.h NupContents),
// and each base game, update and DLC in it is handed to found with the file's full path.
// version: an update's version number, the base game's own; version_text is the update's display
// version ("3.0.3"), empty when it has none. For the rules of content_compat.h: build_ids, the base
// game's or update's code build IDs (64 hex digits each, separated by spaces; empty when they could
// not be read), and required, the application version a DLC needs.
// An update or DLC that cannot be opened for want of a title key comes as LOCKED_*: version is its
// content meta's, and required is 1 when a ticket for it came with the file but gave no key.
enum {
    EDEN_CONTENT_BASE = 0,
    EDEN_CONTENT_UPDATE = 1,
    EDEN_CONTENT_DLC = 2,
    EDEN_CONTENT_LOCKED_UPDATE = 3,
    EDEN_CONTENT_LOCKED_DLC = 4,
};
typedef void (*eden_found_content)(void* user, const char* path, int kind, uint64_t title_id, uint32_t version,
                                   const char* version_text, const char* build_ids, uint32_t required);
// Returns how many contents were found.
int eden_list_contents(const char* path, const char* keys_dir, eden_found_content found, void* user);
// How large the game would be in one .nup file with every update in these files (one_file_size.h): the base game's own
// file and those eden_game_addon_files found. Reads only. `step` is asked often, and stops it by returning nonzero.
struct eden_one_file {
    uint64_t now;     // the files with the game or an update in them, together
    uint64_t shared;  // in one file, equal files kept once
    uint64_t packed;  // and compressed, about
    unsigned updates;
};
typedef int (*eden_one_file_step)(void* user, uint64_t done, uint64_t total);
// Returns 1 when it was measured, 0 when it could not be (why goes to the log), -1 when it was stopped.
int eden_measure_one_file(const char* const* files, size_t count, uint64_t title_id, const char* keys_dir,
                          eden_one_file_step step, void* user, struct eden_one_file* size);
// For a base game: the newest update's display version (empty without one) and its DLC count.
// Returns nonzero when either exists.
int eden_game_addons(uint64_t title_id, char* update_version, size_t capacity, unsigned* dlc_count);

// Save transfer for one game (ryujinx_saves.h). Sources, in the game files folder next to roms/:
// save-import/<title ID>/ (a save folder copied by hand) or ryujinx/ (a Ryujinx data folder).
enum {
    EDEN_SAVE_NONE = 0,      // nothing to import for the game
    EDEN_SAVE_FOLDER = 1,    // save-import/<title ID>/
    EDEN_SAVE_RYUJINX = 2,   // ryujinx/
};
int eden_save_import_source(uint64_t title_id);
enum {
    EDEN_SAVE_DONE = 0,
    EDEN_SAVE_NOTHING = 1,   // no source (import), or the game has no save yet (export)
    EDEN_SAVE_NO_USER = 2,   // EglantinePS5 has not created its user: start any game once
    EDEN_SAVE_FAILED = 3,    // the copy failed; the current save is unchanged
};
// Copies the game's saves from the source into EglantinePS5's, after moving the current ones to
// /data/Tengu/backup/save-import (path receives that folder, or stays empty when the game
// had no save).
int eden_save_import(uint64_t title_id, char* path, size_t capacity);
// Copies the game's saves to save-export/<title ID>-<date>-<time>/ (account/ and device/) in the
// game files folder; path receives that folder.
int eden_save_export(uint64_t title_id, char* path, size_t capacity);

#ifdef __cplusplus
}
#endif
