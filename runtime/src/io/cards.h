// IC cards: the cards the players keep in the cabinet's card readers (io/baseboard.cpp emulates the readers). Each
// card is a file in the cards folder (work/cards in the data folder): the card's memory as the reader sees it.
// Each player's card is a setting (card_p1 / card_p2, GSQUAD_CARD_P1 / P2): "" none, "new" a new card (made when the
// game first looks for it, then that player's setting), else a card's file name.
//
// KEEP COMPATIBLE: players' progress lives on these cards. Never change between versions: the folder (work/cards in the
// data folder), the file format (the card's 648 bytes as the reader sees them, nothing added), the .bin names, the
// serial made from the card's number (serial()), or how a setting names a card. Backups: work/cards/backup (cards.cpp).
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace vc3::io::cards {

constexpr size_t kBlocks = 81, kBlockSize = 8, kCardSize = kBlocks * kBlockSize;

std::string folder();

struct Info {
    std::string file;   // file name in the folder (the setting's value)
    std::string label;  // shown in the launcher / pause menu (the player's name on it, or its number)
};
std::vector<Info> list();  // the cards in the folder, oldest first
// Deletes a card's file (a file name from list()); false when it couldn't be.
bool remove(const std::string& file);
// The label for a setting value ("" / "new" / a file name).
std::string label(const std::string& value);

// Player p's choice now (the setting at start; the pause menu can change it while playing).
std::string selected(int p);
void select(int p, const std::string& value);

// The reader side (any thread; the data stays valid until the next select). Whether player p has a card in their
// reader, its 8-byte serial number, and its memory (a "new" choice makes the card here).
bool present(int p);
// Whether the game has player p's card slot open (asking for a card: games/ghostsquad/hooks.cpp), and whether the card
// is in the reader now: chosen and the slot open (as a player who puts the card in when asked and takes it out after).
void set_slot_open(int p, bool open);
bool in_reader(int p);
// The game let go of player p's card ("Remove card", or done after saving at the end): the player takes it out. Their
// game over (or not playing): a card taken out goes back in when the game asks for one.
void take_out(int p);
void end_of_game(int p);
void serial(int p, uint8_t out[8]);
bool read(int p, size_t block, size_t count, uint8_t* out);
bool write(int p, size_t block, size_t count, const uint8_t* data);  // (saved to the card's file at once)

}  // namespace vc3::io::cards
