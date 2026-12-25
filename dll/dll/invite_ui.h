// custom: [main::invite_ui], small native window for sending/answering invites without the overlay
#ifndef INVITE_UI_INCLUDE_H
#define INVITE_UI_INCLUDE_H

#include <cstdint>
#include <string>
#include <vector>

namespace invite_ui {

struct Peer {
    uint64_t id = 0;
    std::string name{}; // utf8
    bool can_join = false;
    bool together = false; // already in our session
};

// what the game offers right now
enum class Support {
    none,   // no lobby and no connect string, the game may not support invites at all
    ready,
    full,   // the lobby has no free slot
    locked, // the game doesn't let anyone join the lobby
};

enum class Kind {
    invite,  // invite friend_id to whatever we currently play
    join,    // join friend_id without having an invite
    accept,  // accept the invite in lobby_id/connect
    link,    // open the web page in connect
    save,    // the user changed the name (connect) and the language
    opened,  // the panel was opened by the user
    closed,
};

struct Action {
    Kind kind = Kind::closed;
    uint64_t friend_id = 0;
    uint64_t lobby_id = 0;
    std::string connect{};
    std::string language{};
};

// Starts the window thread. keys: names like in overlay::hotkeys key_combo, empty = shift + tab
void start(const std::vector<std::string> &keys);

// Open the panel, same as pressing the keys
void open_panel();

// Show an incoming invite, this never takes the focus
void add_request(uint64_t friend_id, const std::string &name, uint64_t lobby_id, const std::string &connect);

// Tell that somebody started the same game
void add_online(uint64_t friend_id, const std::string &name);

// Ask the user whether a web page may be opened, anything but http(s) is ignored
void add_link(const std::string &url);

// Open a web page in the default browser
void open_url(const std::string &url);

// Call these from the callbacks loop
void set_profile(const std::string &name, const std::string &language, uint64_t steam_id);
bool is_open();
void update(const std::vector<Peer> &peers, Support support);
bool poll(Action &out);

}

#endif // INVITE_UI_INCLUDE_H
