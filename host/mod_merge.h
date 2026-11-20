/* (hookshot) Two mods' copies of a shared game file, merged into one at the start (host/mod_merge.c): the GameData list
   (GameData/GameDataList.<version>.byml.zs) and the message archives (Mals/<language>.sarc.zs). host/mods.c asks for each such file that
   two or more enabled mods have (or one, for a message archive the build reworded in texts/), and serves the result in
   the winner's place. */
#pragma once
#include <stddef.h>
#include <stdint.h>

/* the merge a RomFS path takes (key: lower case, '/'): HOS_MERGE_GAMEDATA, HOS_MERGE_MALS, or 0 none */
enum { HOS_MERGE_GAMEDATA = 1, HOS_MERGE_MALS = 2 };
int hos_mod_merge_kind(const char *key);

/* 0 under HOS_MOD_MERGE=0 (no merging: the winner's file is served, as before) */
int hos_mod_merge_on(void);

/* one file: rel its RomFS path, game the game's file, texts the build's PC wording of it or NULL, mods the n mods' files in
   the list's order (the winner last). The result goes to <cache_dir>merge/<rel> (reused while the inputs' sizes and times
   are the same): 1 with its path in out; 0 when the winner's file is to be served (the log says why) */
int hos_mod_merge_file(const char *rel, const char *game, const char *texts, const char *const *mods, int n,
                       const char *cache_dir, char *out, size_t cap);

/* the same in memory, on the files' plain bytes (what the checks call): a malloc'd result, or NULL with why */
uint8_t *hos_merge_gamedata(const uint8_t *game, size_t game_n, const uint8_t *const *mods, const size_t *mods_n, int n,
                            size_t *out_n, char *why, size_t why_cap);
uint8_t *hos_merge_mals(const uint8_t *game, size_t game_n, const uint8_t *base, size_t base_n, const uint8_t *const *mods,
                        const size_t *mods_n, int n, size_t *out_n, char *why, size_t why_cap);

/* each format read and written back (the checks: the same bytes for the game's files), or NULL with why */
uint8_t *hos_byml_roundtrip(const uint8_t *b, size_t n, size_t *out_n, char *why, size_t why_cap);
uint8_t *hos_sarc_roundtrip(const uint8_t *b, size_t n, size_t *out_n, char *why, size_t why_cap);
uint8_t *hos_msbt_roundtrip(const uint8_t *b, size_t n, size_t *out_n, char *why, size_t why_cap);
