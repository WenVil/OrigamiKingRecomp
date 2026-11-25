// The supported game versions, by the main program's build ID (exefs/main, 0x40..0x53). Each one has its own
// address tables: game_addresses/patches_<key>.h and runtime_<key>.h, with the same names. An unknown build ID is
// refused: there is no fallback table. tools/game_addresses.py reads this same file.
// An X-macro list (no include guard): GA_VERSION(key, label, main build ID) and
// GA_RELEASE(key, label, SHA-256 of exefs/main.npdm).
//
// 1.0.1 and 1.1.0 share one main program (and the same romfs), so they share one table and one build of the game
// code. Only their main.npdm differs: GA_RELEASE tells them apart for the start screen and the log.

// Supported Paper Mario: The Origami King versions (Title ID: 0100A3900C3E2000), identified by
// main.nso Build ID (0x40..0x53, 40 uppercase hex digits):
GA_VERSION(v_ok_101, "Origami King 1.0.1", "E74395F066FD8CCB51EC17B39B3DA2C8CF520089")
