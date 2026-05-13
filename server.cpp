#include <sys/types.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <ctime>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>
#include <cmath>

namespace {

const int kDefaultPort = 55555;
const int kListenBacklog = 16;
const int kMaxLine = 4096;
const int kDefaultGameTime = 600;
const int kMaxBlockCount = 20;
const int kStartRating = 1200;
const char *kDataFile = "server_data.db";

enum LoginStage {
    STAGE_LOGIN_NAME,
    STAGE_LOGIN_PASSWORD,
    STAGE_COMMAND,
    STAGE_MAIL_BODY
};

struct Mail {
    int id;
    std::string from;
    std::string title;
    std::string body;
    bool isRead;
    std::time_t createdAt;
};

struct User {
    std::string name;
    std::string password;
    std::string info;
    int wins;
    int losses;
    int rating;
    bool quiet;
    std::set<std::string> blocked;
    std::vector<Mail> mailbox;

    User() : wins(0), losses(0), rating(kStartRating), quiet(false) {}
};

struct MatchRequest {
    std::string challenger;
    std::string target;
    char challengerColor;
    int baseTime;
    std::time_t createdAt;
};

struct Game {
    int id;
    std::string black;
    std::string white;
    char board[3][3];
    char turn;
    int blackTimeLeft;
    int whiteTimeLeft;
    std::time_t lastMoveAt;
    bool finished;
    std::string result;
    std::set<std::string> observers;

    Game() : id(0), turn('B'), blackTimeLeft(0), whiteTimeLeft(0),
             lastMoveAt(0), finished(false) {
        std::memset(board, ' ', sizeof(board));
    }
};

struct Session {
    int fd;
    LoginStage stage;
    std::string buffer;
    std::string pendingName;
    std::string username;
    bool isGuest;
    bool closing;
    int observingGameId;
    std::string composeTo;
    std::string composeTitle;
    std::string composeBuffer;
    int promptCount;

    Session() : fd(-1), stage(STAGE_LOGIN_NAME), isGuest(false),
                closing(false), observingGameId(-1), promptCount(0) {}
};

struct ServerState {
    std::map<std::string, User> users;
    std::map<int, Session> sessionsByFd;
    std::map<std::string, int> onlineByUser;
    std::vector<MatchRequest> pendingMatches;
    std::vector<Game> games;
    int nextGameId;
    int nextMailId;
    std::time_t lastSaveAt;

    ServerState() : nextGameId(1), nextMailId(1), lastSaveAt(0) {}
};

// Removes leading and trailing whitespace from one input line.
std::string trim(const std::string &s) {
    std::string::size_type begin = 0;
    while (begin < s.size() && std::isspace(static_cast<unsigned char>(s[begin]))) {
        ++begin;
    }
    std::string::size_type end = s.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(s[end - 1]))) {
        --end;
    }
    return s.substr(begin, end - begin);
}

// Returns a lowercase copy used for case-insensitive command checks.
std::string lower(const std::string &s) {
    std::string out = s;
    for (std::string::size_type i = 0; i < out.size(); ++i) {
        out[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(out[i])));
    }
    return out;
}

// Splits one tab-delimited persistence record into fields.
std::vector<std::string> splitTabs(const std::string &line) {
    std::vector<std::string> parts;
    std::string current;
    for (std::string::size_type i = 0; i < line.size(); ++i) {
        if (line[i] == '\t') {
            parts.push_back(current);
            current.clear();
        } else {
            current.push_back(line[i]);
        }
    }
    parts.push_back(current);
    return parts;
}

// Splits a simple delimited list used for stored blocked-user names.
std::vector<std::string> splitChar(const std::string &s, char delim) {
    std::vector<std::string> parts;
    std::string current;
    for (std::string::size_type i = 0; i < s.size(); ++i) {
        if (s[i] == delim) {
            if (!current.empty()) {
                parts.push_back(current);
            }
            current.clear();
        } else {
            current.push_back(s[i]);
        }
    }
    if (!current.empty()) {
        parts.push_back(current);
    }
    return parts;
}

// Joins a set into a comma-separated string for persistence.
std::string joinSet(const std::set<std::string> &items) {
    std::string out;
    for (std::set<std::string>::const_iterator it = items.begin(); it != items.end(); ++it) {
        if (!out.empty()) {
            out += ",";
        }
        out += *it;
    }
    return out;
}

// Escapes newlines and separators before writing records to disk.
std::string escapeField(const std::string &s) {
    std::string out;
    for (std::string::size_type i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (c == '\\') {
            out += "\\\\";
        } else if (c == '\n') {
            out += "\\n";
        } else if (c == '\r') {
            out += "\\r";
        } else if (c == '\t') {
            out += "\\t";
        } else {
            out += c;
        }
    }
    return out;
}

// Reverses field escaping when loading persisted records.
std::string unescapeField(const std::string &s) {
    std::string out;
    for (std::string::size_type i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            char n = s[++i];
            if (n == 'n') {
                out += '\n';
            } else if (n == 'r') {
                out += '\r';
            } else if (n == 't') {
                out += '\t';
            } else {
                out += n;
            }
        } else {
            out += s[i];
        }
    }
    return out;
}

// Validates new registered usernames and rejects the reserved guest name.
bool isValidUsername(const std::string &name) {
    if (name.empty() || name.size() > 20) {
        return false;
    }
    for (std::string::size_type i = 0; i < name.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(name[i]);
        if (!std::isalnum(c) && c != '_') {
            return false;
        }
    }
    return lower(name) != "guest";
}

// Writes raw text to the socket, retrying if interrupted by a signal.
void sendRaw(int fd, const std::string &text) {
    const char *data = text.c_str();
    std::size_t total = 0;
    while (total < text.size()) {
        ssize_t written = write(fd, data + total, text.size() - total);
        if (written <= 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        total += static_cast<std::size_t>(written);
    }
}

void sendLine(int fd, const std::string &text) {
    sendRaw(fd, text + "\r\n");
}

// Returns the command reference text shown after login and for help requests.
std::string commandListText() {
    return
        "Commands supported:\n"
        "  who                     # List all online users\n"
        "  stats [name]            # Display user information\n"
        "  game                    # list all current games\n"
        "  observe <game_num>      # Observe a game\n"
        "  unobserve               # Unobserve a game\n"
        "  match <name> <b|w> [t]  # Try to start a game\n"
        "  <A|B|C><1|2|3>          # Make a move in a game\n"
        "  resign                  # Resign a game\n"
        "  refresh                 # Refresh a game\n"
        "  shout <msg>             # shout <msg> to every one online\n"
        "  tell <name> <msg>       # tell user <name> message\n"
        "  kibitz <msg>            # Comment on a game when observing\n"
        "  ' <msg>                 # Comment on a game\n"
        "  quiet                   # Quiet mode, no broadcast messages\n"
        "  nonquiet                # Non-quiet mode\n"
        "  block <id>              # No more communication from <id>\n"
        "  unblock <id>            # Allow communication from <id>\n"
        "  listmail                # List the header of the mails\n"
        "  readmail <msg_num>      # Read the particular mail\n"
        "  deletemail <msg_num>    # Delete the particular mail\n"
        "  mail <id> <title>       # Send id a mail\n"
        "  info <msg>              # change your information to <msg>\n"
        "  passwd <new>            # change password\n"
        "  exit                    # quit the system\n"
        "  quit                    # quit the system\n"
        "  help                    # print this message\n"
        "  ?                       # print this message";
}

void sendServerBanner(int fd) {
    sendLine(fd, "                       -=-= AUTHORIZED USERS ONLY =-=-");
    sendLine(fd, "You are attempting to log into online tic-tac-toe Server.  ");
    sendLine(fd, "Please be advised by continuing that you agree to the terms of the ");
    sendLine(fd, "Computer Access and Usage Policy of online tic-tac-toe Server.");
    sendLine(fd, "");
    sendLine(fd, "");
}

void sendWelcomeBanner(int fd) {
    sendLine(fd, "            %%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%");
    sendLine(fd, "            %                                         %");
    sendLine(fd, "             %              Welcome to               %");
    sendLine(fd, "              %     Online Tic-tac-toe  Server      %");
    sendLine(fd, "             %                                        %");
    sendLine(fd, "            %                                          %");
    sendLine(fd, "            %%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%%");
    sendLine(fd, "");
    sendLine(fd, "");
}

void sendGoodbye(int fd) {
    sendLine(fd, "Thank you for using Online Tic-tac-toe Server.");
    sendLine(fd, "See you next time.");
}

// Prints the telnet prompt for the session's current login or command state.
void prompt(Session &session) {
    if (session.stage == STAGE_LOGIN_NAME) {
        sendRaw(session.fd, "username (guest): ");
    } else if (session.stage == STAGE_LOGIN_PASSWORD) {
        sendRaw(session.fd, "password: ");
    } else if (session.stage == STAGE_COMMAND) {
        std::string name = session.isGuest ? "guest" : session.username;
        sendRaw(session.fd, "<" + name + ": " + std::to_string(session.promptCount) + "> ");
    }
}

char displayStone(char stone) {
    if (stone == 'B') {
        return '#';
    }
    if (stone == 'W') {
        return 'O';
    }
    return '.';
}

// Renders the current tic-tac-toe board and player clocks in a sample-like format.
std::string boardToString(const Game &game) {
    std::ostringstream out;
    out << "Black:" << std::string(15 - std::min<std::size_t>(15, game.black.size()), ' ') << game.black
        << "       White:" << std::string(11 - std::min<std::size_t>(11, game.white.size()), ' ') << game.white << "\n";
    out << " Time:" << std::string(6, ' ') << game.blackTimeLeft << " seconds"
        << "        Time:" << std::string(6, ' ') << game.whiteTimeLeft << " seconds\n";
    out << "\n";
    out << "   1  2  3\n";
    out << "A  " << displayStone(game.board[0][0]) << "  " << displayStone(game.board[0][1]) << "  " << displayStone(game.board[0][2]) << " \n";
    out << "B  " << displayStone(game.board[1][0]) << "  " << displayStone(game.board[1][1]) << "  " << displayStone(game.board[1][2]) << " \n";
    out << "C  " << displayStone(game.board[2][0]) << "  " << displayStone(game.board[2][1]) << "  " << displayStone(game.board[2][2]) << " ";
    return out.str();
}

// Checks whether one user has blocked communication from another.
bool userBlocks(const User &receiver, const std::string &sender) {
    return receiver.blocked.find(sender) != receiver.blocked.end();
}

// Looks up the active session for an online username.
Session *findSessionByUser(ServerState &state, const std::string &name) {
    std::map<std::string, int>::iterator it = state.onlineByUser.find(name);
    if (it == state.onlineByUser.end()) {
        return NULL;
    }
    std::map<int, Session>::iterator sit = state.sessionsByFd.find(it->second);
    if (sit == state.sessionsByFd.end()) {
        return NULL;
    }
    return &sit->second;
}

// Finds the currently running game for a player, if any.
Game *findActiveGameByPlayer(ServerState &state, const std::string &name) {
    for (std::vector<Game>::iterator it = state.games.begin(); it != state.games.end(); ++it) {
        if (!it->finished && (it->black == name || it->white == name)) {
            return &*it;
        }
    }
    return NULL;
}

// Finds a game record by its numeric game id.
Game *findGameById(ServerState &state, int id) {
    for (std::vector<Game>::iterator it = state.games.begin(); it != state.games.end(); ++it) {
        if (it->id == id) {
            return &*it;
        }
    }
    return NULL;
}

// Returns the username whose turn it currently is.
std::string currentPlayerName(const Game &game) {
    return game.turn == 'B' ? game.black : game.white;
}

// Returns the active player's remaining clock by reference.
int &currentPlayerTime(Game &game) {
    return game.turn == 'B' ? game.blackTimeLeft : game.whiteTimeLeft;
}

// Returns the username of the non-active player.
std::string otherPlayerName(const Game &game) {
    return game.turn == 'B' ? game.white : game.black;
}

// Checks rows, columns, and diagonals for a winning three-in-a-row.
bool checkWinner(const Game &game, char stone) {
    int i;
    for (i = 0; i < 3; ++i) {
        if (game.board[i][0] == stone && game.board[i][1] == stone && game.board[i][2] == stone) {
            return true;
        }
        if (game.board[0][i] == stone && game.board[1][i] == stone && game.board[2][i] == stone) {
            return true;
        }
    }
    if (game.board[0][0] == stone && game.board[1][1] == stone && game.board[2][2] == stone) {
        return true;
    }
    if (game.board[0][2] == stone && game.board[1][1] == stone && game.board[2][0] == stone) {
        return true;
    }
    return false;
}

// Detects a draw by checking whether any empty squares remain.
bool boardFull(const Game &game) {
    int r;
    int c;
    for (r = 0; r < 3; ++r) {
        for (c = 0; c < 3; ++c) {
            if (game.board[r][c] == ' ') {
                return false;
            }
        }
    }
    return true;
}

// Applies a simple Elo-style update after a decisive result.
void recalcRating(User &winner, User &loser) {
    double expectedWinner = 1.0 / (1.0 + std::pow(10.0, (loser.rating - winner.rating) / 400.0));
    double expectedLoser = 1.0 / (1.0 + std::pow(10.0, (winner.rating - loser.rating) / 400.0));
    int k = 32;
    winner.rating = static_cast<int>(winner.rating + k * (1.0 - expectedWinner));
    loser.rating = static_cast<int>(loser.rating + k * (0.0 - expectedLoser));
}

void maybeSave(ServerState &state);

// Sends a message to a logged-in user if they currently have an active session.
void deliverToUser(ServerState &state, const std::string &recipient, const std::string &message) {
    Session *session = findSessionByUser(state, recipient);
    if (session != NULL) {
        sendLine(session->fd, message);
    }
}

// Broadcasts a shout-style message to online users who allow it.
void broadcast(ServerState &state, const std::string &sender, const std::string &message) {
    for (std::map<std::string, int>::const_iterator it = state.onlineByUser.begin();
         it != state.onlineByUser.end(); ++it) {
        if (it->first == sender) {
            continue;
        }
        std::map<std::string, User>::iterator uit = state.users.find(it->first);
        if (uit == state.users.end()) {
            continue;
        }
        if (uit->second.quiet || userBlocks(uit->second, sender)) {
            continue;
        }
        deliverToUser(state, it->first, message);
    }
}

// Broadcasts an in-game event to players and observers of one game.
void broadcastGame(ServerState &state, const Game &game, const std::string &sender, const std::string &message) {
    std::set<std::string> recipients = game.observers;
    recipients.insert(game.black);
    recipients.insert(game.white);
    for (std::set<std::string>::const_iterator it = recipients.begin(); it != recipients.end(); ++it) {
        if (*it == sender) {
            continue;
        }
        std::map<std::string, User>::iterator uit = state.users.find(*it);
        if (uit == state.users.end()) {
            continue;
        }
        if (uit->second.quiet || userBlocks(uit->second, sender)) {
            continue;
        }
        deliverToUser(state, *it, message);
    }
}

// Reports whether a guest session is currently connected.
bool anyGuestOnline(const ServerState &state) {
    for (std::map<int, Session>::const_iterator it = state.sessionsByFd.begin();
         it != state.sessionsByFd.end(); ++it) {
        if (it->second.isGuest) {
            return true;
        }
    }
    return false;
}

// Removes a user from every observer list when they switch or disconnect.
void removeObserverFromGames(ServerState &state, const std::string &name) {
    for (std::vector<Game>::iterator it = state.games.begin(); it != state.games.end(); ++it) {
        it->observers.erase(name);
    }
}

void saveState(ServerState &state);

// Finalizes a game, updates records, and notifies players and observers.
void finishGame(ServerState &state, Game &game, const std::string &winnerName,
                const std::string &loserName, const std::string &reason) {
    if (game.finished) {
        return;
    }
    game.finished = true;
    game.result = winnerName.empty() ? reason : winnerName + " wins (" + reason + ")";
    if (!winnerName.empty() && !loserName.empty()) {
        User &winner = state.users[winnerName];
        User &loser = state.users[loserName];
        winner.wins += 1;
        loser.losses += 1;
        recalcRating(winner, loser);
    }
    std::string finalBoard = boardToString(game);
    std::set<std::string> recipients = game.observers;
    recipients.insert(game.black);
    recipients.insert(game.white);
    for (std::set<std::string>::const_iterator it = recipients.begin(); it != recipients.end(); ++it) {
        if (reason == "resignation" && !loserName.empty()) {
            deliverToUser(state, *it, loserName + " resigned.");
        } else if (reason == "disconnect" && !loserName.empty()) {
            deliverToUser(state, *it, loserName + " disconnected.");
        } else if (reason == "time" && !loserName.empty()) {
            deliverToUser(state, *it, loserName + " lost by time.");
        } else {
            deliverToUser(state, *it, "Game " + std::to_string(game.id) + " finished: " + game.result);
        }
        deliverToUser(state, *it, finalBoard);
    }
    saveState(state);
}

// Persists registered users, mailbox contents, and account settings to disk.
void saveState(ServerState &state) {
    std::ofstream out(kDataFile);
    if (!out) {
        return;
    }
    out << "META\t" << state.nextMailId << "\t" << state.nextGameId << "\n";
    for (std::map<std::string, User>::const_iterator it = state.users.begin(); it != state.users.end(); ++it) {
        const User &user = it->second;
        out << "USER\t"
            << user.name << "\t"
            << escapeField(user.password) << "\t"
            << user.rating << "\t"
            << user.wins << "\t"
            << user.losses << "\t"
            << (user.quiet ? 1 : 0) << "\t"
            << escapeField(user.info) << "\t"
            << escapeField(joinSet(user.blocked))
            << "\n";
        for (std::vector<Mail>::const_iterator mit = user.mailbox.begin(); mit != user.mailbox.end(); ++mit) {
            out << "MAIL\t"
                << user.name << "\t"
                << mit->id << "\t"
                << escapeField(mit->from) << "\t"
                << escapeField(mit->title) << "\t"
                << (mit->isRead ? 1 : 0) << "\t"
                << static_cast<long>(mit->createdAt) << "\t"
                << escapeField(mit->body)
                << "\n";
        }
    }
    state.lastSaveAt = std::time(NULL);
}

// Periodically flushes persistent state without saving on every command.
void maybeSave(ServerState &state) {
    std::time_t now = std::time(NULL);
    if (state.lastSaveAt == 0 || now - state.lastSaveAt >= 300) {
        saveState(state);
    }
}

// Restores persistent account and mailbox state from the data file if it exists.
void loadState(ServerState &state) {
    std::ifstream in(kDataFile);
    if (!in) {
        return;
    }
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line[line.size() - 1] == '\r') {
            line.erase(line.size() - 1);
        }
        std::vector<std::string> parts = splitTabs(line);
        if (parts.empty()) {
            continue;
        }
        if (parts[0] == "META" && parts.size() >= 3) {
            state.nextMailId = std::atoi(parts[1].c_str());
            state.nextGameId = std::atoi(parts[2].c_str());
        } else if (parts[0] == "USER" && parts.size() >= 9) {
            User user;
            user.name = parts[1];
            user.password = unescapeField(parts[2]);
            user.rating = std::atoi(parts[3].c_str());
            user.wins = std::atoi(parts[4].c_str());
            user.losses = std::atoi(parts[5].c_str());
            user.quiet = std::atoi(parts[6].c_str()) != 0;
            user.info = unescapeField(parts[7]);
            std::vector<std::string> blocked = splitChar(unescapeField(parts[8]), ',');
            for (std::vector<std::string>::const_iterator it = blocked.begin(); it != blocked.end(); ++it) {
                user.blocked.insert(*it);
            }
            state.users[user.name] = user;
        } else if (parts[0] == "MAIL" && parts.size() >= 8) {
            std::map<std::string, User>::iterator uit = state.users.find(parts[1]);
            if (uit == state.users.end()) {
                continue;
            }
            Mail mail;
            mail.id = std::atoi(parts[2].c_str());
            mail.from = unescapeField(parts[3]);
            mail.title = unescapeField(parts[4]);
            mail.isRead = std::atoi(parts[5].c_str()) != 0;
            mail.createdAt = static_cast<std::time_t>(std::atol(parts[6].c_str()));
            mail.body = unescapeField(parts[7]);
            uit->second.mailbox.push_back(mail);
        }
    }
    state.lastSaveAt = std::time(NULL);
}

// Reuses the login command list for help and question-mark commands.
std::string helpText() {
    return commandListText();
}

// Parses moves like A1 or C3 into zero-based board coordinates.
bool parseMove(const std::string &move, int &row, int &col) {
    if (move.size() != 2) {
        return false;
    }
    char x = static_cast<char>(std::toupper(static_cast<unsigned char>(move[0])));
    char y = move[1];
    if (x < 'A' || x > 'C' || y < '1' || y > '3') {
        return false;
    }
    row = x - 'A';
    col = y - '1';
    return true;
}

// Sends the current board position to a player or observer.
void showGameState(ServerState &state, const Game &game, const std::string &recipient) {
    deliverToUser(state, recipient, boardToString(game));
}

// Drops pending match requests involving a user who left or started a game.
void removePendingMatches(ServerState &state, const std::string &name) {
    std::vector<MatchRequest> next;
    for (std::vector<MatchRequest>::const_iterator it = state.pendingMatches.begin();
         it != state.pendingMatches.end(); ++it) {
        if (it->challenger != name && it->target != name) {
            next.push_back(*it);
        }
    }
    state.pendingMatches.swap(next);
}

// Cleans up one socket, pending invites, observers, and disconnect losses.
void closeSession(ServerState &state, int fd) {
    std::map<int, Session>::iterator sit = state.sessionsByFd.find(fd);
    if (sit == state.sessionsByFd.end()) {
        return;
    }
    Session session = sit->second;
    if (!session.username.empty() && !session.isGuest) {
        state.onlineByUser.erase(session.username);
        removeObserverFromGames(state, session.username);
        Game *game = findActiveGameByPlayer(state, session.username);
        if (game != NULL) {
            std::string winner = (game->black == session.username) ? game->white : game->black;
            finishGame(state, *game, winner, session.username, "disconnect");
        }
        removePendingMatches(state, session.username);
    }
    close(fd);
    state.sessionsByFd.erase(sit);
}

// Accepts a reciprocal match request and creates a fresh game record.
void startGame(ServerState &state, const MatchRequest &request) {
    Game game;
    game.id = state.nextGameId++;
    if (request.challengerColor == 'b') {
        game.black = request.challenger;
        game.white = request.target;
    } else {
        game.black = request.target;
        game.white = request.challenger;
    }
    game.blackTimeLeft = request.baseTime;
    game.whiteTimeLeft = request.baseTime;
    game.lastMoveAt = std::time(NULL);
    state.games.push_back(game);

    Game &created = state.games.back();
    showGameState(state, created, created.black);
    showGameState(state, created, created.white);
    deliverToUser(state, created.black, "You are black and move first.");
    deliverToUser(state, created.white, "You are white.");
}

// Handles the match command, including invites and reciprocal acceptance.
void handleMatch(ServerState &state, Session &session, const std::string &rest) {
    std::istringstream in(rest);
    std::string target;
    std::string colorText;
    int baseTime = kDefaultGameTime;
    in >> target >> colorText;
    if (target.empty() || colorText.empty()) {
        sendLine(session.fd, "Usage: match <name> <b|w> [t]");
        return;
    }
    if (session.username == target) {
        sendLine(session.fd, "You cannot match yourself.");
        return;
    }
    if (findActiveGameByPlayer(state, session.username) != NULL) {
        sendLine(session.fd, "You are already in a game.");
        return;
    }
    if (findActiveGameByPlayer(state, target) != NULL) {
        sendLine(session.fd, "That user is already in a game.");
        return;
    }
    if (state.users.find(target) == state.users.end() || findSessionByUser(state, target) == NULL) {
        sendLine(session.fd, "That user is not online.");
        return;
    }
    if (!(colorText == "b" || colorText == "w" || colorText == "B" || colorText == "W")) {
        sendLine(session.fd, "Color must be b or w.");
        return;
    }
    if (!(in >> baseTime)) {
        baseTime = kDefaultGameTime;
    }
    if (baseTime <= 0) {
        sendLine(session.fd, "Time must be positive.");
        return;
    }
    char requestedColor = static_cast<char>(std::tolower(static_cast<unsigned char>(colorText[0])));

    for (std::vector<MatchRequest>::iterator it = state.pendingMatches.begin();
         it != state.pendingMatches.end(); ++it) {
        if (it->challenger == target && it->target == session.username) {
            char expectedColor = (it->challengerColor == 'b') ? 'w' : 'b';
            if (requestedColor == expectedColor && it->baseTime == baseTime) {
                MatchRequest accepted = *it;
                state.pendingMatches.erase(it);
                startGame(state, accepted);
                maybeSave(state);
                return;
            }
        }
    }

    MatchRequest request;
    request.challenger = session.username;
    request.target = target;
    request.challengerColor = requestedColor;
    request.baseTime = baseTime;
    request.createdAt = std::time(NULL);
    state.pendingMatches.push_back(request);
    sendLine(session.fd, "Trying to match " + target + ".");
    std::ostringstream msg;
    msg << session.username << " invite your for a game <match "
        << session.username << " " << (requestedColor == 'b' ? "w" : "b")
        << " " << baseTime << ">.";
    deliverToUser(state, target, msg.str());
}

// Validates and applies one board move, then checks for timeout or win conditions.
void handleMove(ServerState &state, Session &session, const std::string &moveText) {
    Game *game = findActiveGameByPlayer(state, session.username);
    int row = 0;
    int col = 0;
    if (game == NULL) {
        sendLine(session.fd, "You are not currently playing.");
        return;
    }
    if (!parseMove(moveText, row, col)) {
        sendLine(session.fd, "Invalid move.");
        return;
    }
    bool isBlack = game->black == session.username;
    if ((game->turn == 'B' && !isBlack) || (game->turn == 'W' && isBlack)) {
        sendLine(session.fd, "It is not your turn.");
        return;
    }
    std::time_t now = std::time(NULL);
    int elapsed = static_cast<int>(now - game->lastMoveAt);
    int &timeLeft = currentPlayerTime(*game);
    timeLeft -= elapsed;
    if (timeLeft <= 0) {
        std::string winner = otherPlayerName(*game);
        finishGame(state, *game, winner, session.username, "time");
        return;
    }
    if (game->board[row][col] != ' ') {
        sendLine(session.fd, "That position is occupied.");
        return;
    }
    game->board[row][col] = isBlack ? 'B' : 'W';
    game->lastMoveAt = now;
    game->turn = isBlack ? 'W' : 'B';

    std::string moveMsg = session.username + " plays " + std::string(1, static_cast<char>('A' + row)) +
                          std::string(1, static_cast<char>('1' + col));
    broadcastGame(state, *game, "", moveMsg);
    showGameState(state, *game, game->black);
    showGameState(state, *game, game->white);
    for (std::set<std::string>::const_iterator it = game->observers.begin(); it != game->observers.end(); ++it) {
        showGameState(state, *game, *it);
    }

    if (checkWinner(*game, isBlack ? 'B' : 'W')) {
        std::string loser = isBlack ? game->white : game->black;
        finishGame(state, *game, session.username, loser, "three in a row");
        return;
    }
    if (boardFull(*game)) {
        game->finished = true;
        game->result = "draw";
        std::set<std::string> recipients = game->observers;
        recipients.insert(game->black);
        recipients.insert(game->white);
        for (std::set<std::string>::const_iterator it = recipients.begin(); it != recipients.end(); ++it) {
            deliverToUser(state, *it, "Game " + std::to_string(game->id) + " finished: draw");
        }
        maybeSave(state);
    }
}

// Looks up a mailbox entry by its numeric message id.
Mail *findMail(User &user, int id) {
    for (std::vector<Mail>::iterator it = user.mailbox.begin(); it != user.mailbox.end(); ++it) {
        if (it->id == id) {
            return &*it;
        }
    }
    return NULL;
}

// Distinguishes coordinate moves from named commands.
bool isMoveCommand(const std::string &command) {
    int row = 0;
    int col = 0;
    return parseMove(command, row, col);
}

// Dispatches one fully read command line from a logged-in session.
void handleCommand(ServerState &state, Session &session, const std::string &rawLine) {
    std::string line = trim(rawLine);
    if (line.empty()) {
        return;
    }
    std::string command;
    std::string rest;
    if (line[0] == '\'') {
        command = "'";
        rest = trim(line.substr(1));
    } else {
        std::string::size_type pos = line.find(' ');
        if (pos == std::string::npos) {
            command = line;
        } else {
            command = line.substr(0, pos);
            rest = trim(line.substr(pos + 1));
        }
    }

    if (isMoveCommand(command)) {
        handleMove(state, session, command);
        return;
    }

    command = lower(command);
    if (command == "help" || command == "?") {
        sendLine(session.fd, helpText());
    } else if (command == "who") {
        int total = static_cast<int>(state.onlineByUser.size()) + (anyGuestOnline(state) ? 1 : 0);
        sendLine(session.fd, "Total " + std::to_string(total) + " user(s) online:");
        if (anyGuestOnline(state)) {
            sendLine(session.fd, "guest");
        }
        for (std::map<std::string, int>::const_iterator it = state.onlineByUser.begin();
             it != state.onlineByUser.end(); ++it) {
            sendLine(session.fd, it->first);
        }
    } else if (command == "stats") {
        std::string target = rest.empty() ? session.username : rest;
        if (target == "guest") {
            sendLine(session.fd, "User: guest");
            sendLine(session.fd, "Info: <none>");
            sendLine(session.fd, "Rating: 0.000");
            sendLine(session.fd, "Wins: 0, Loses: 0");
            sendLine(session.fd, "Quiet: No");
            sendLine(session.fd, "Blocked users: <none>");
            return;
        }
        std::map<std::string, User>::iterator it = state.users.find(target);
        if (it == state.users.end()) {
            sendLine(session.fd, "No such user.");
            return;
        }
        const User &user = it->second;
        sendLine(session.fd, "");
        sendLine(session.fd, "User: " + user.name);
        sendLine(session.fd, std::string("Info: ") + (user.info.empty() ? "<none>" : user.info));
        {
            std::ostringstream out;
            out.setf(std::ios::fixed);
            out.precision(3);
            out << "Rating: " << (static_cast<double>(user.rating) - 1200.0) / 100.0;
            sendLine(session.fd, out.str());
        }
        sendLine(session.fd, "Wins: " + std::to_string(user.wins) + ", Loses: " + std::to_string(user.losses));
        sendLine(session.fd, std::string("Quiet: ") + (user.quiet ? "Yes" : "No"));
        sendLine(session.fd, std::string("Blocked users: ") + (user.blocked.empty() ? "<none>" : joinSet(user.blocked)));
        sendLine(session.fd, "");
        sendLine(session.fd, user.name + (findSessionByUser(state, user.name) != NULL ? " is currently online." : " is currently offline."));
    } else if (command == "register") {
        if (!session.isGuest) {
            sendLine(session.fd, "Register is only available to guest.");
            return;
        }
        std::istringstream in(rest);
        std::string name;
        std::string password;
        in >> name >> password;
        if (!isValidUsername(name) || password.empty()) {
            sendLine(session.fd, "register username password");
            return;
        }
        if (state.users.find(name) != state.users.end()) {
            sendLine(session.fd, name + " has been registered. Please change a username");
            return;
        }
        User user;
        user.name = name;
        user.password = password;
        state.users[name] = user;
        saveState(state);
        sendLine(session.fd, "User registered.");
    } else if (command == "tell") {
        if (session.isGuest) {
            sendLine(session.fd, "Guest is only for registration, help, stats, who, and exit.");
            return;
        }
        std::istringstream in(rest);
        std::string target;
        in >> target;
        std::string message;
        std::getline(in, message);
        message = trim(message);
        if (target.empty() || message.empty()) {
            sendLine(session.fd, "Usage: tell <name> <msg>");
            return;
        }
        Session *targetSession = findSessionByUser(state, target);
        if (targetSession == NULL) {
            sendLine(session.fd, "User " + target + " is not online.");
            return;
        }
        User &targetUser = state.users[target];
        if (userBlocks(targetUser, session.username)) {
            sendLine(session.fd, "You cannot talk to " + target + ". You are blocked");
            return;
        }
        deliverToUser(state, target, session.username + ": " + message);
    } else if (command == "shout") {
        if (session.isGuest) {
            sendLine(session.fd, "Guest is only for registration, help, stats, who, and exit.");
            return;
        }
        if (rest.empty()) {
            sendLine(session.fd, "Usage: shout <msg>");
            return;
        }
        broadcast(state, session.username, "!shout! *" + session.username + "*: " + rest);
        sendLine(session.fd, "!shout! *" + session.username + "*: " + rest);
    } else if (command == "quiet") {
        if (session.isGuest) {
            sendLine(session.fd, "Guest is only for registration, help, stats, who, and exit.");
            return;
        }
        if (session.isGuest) {
            sendLine(session.fd, "Guest settings are not saved.");
            return;
        }
        state.users[session.username].quiet = true;
        saveState(state);
        sendLine(session.fd, "Enter quiet mode.");
    } else if (command == "nonquiet") {
        if (session.isGuest) {
            sendLine(session.fd, "Guest is only for registration, help, stats, who, and exit.");
            return;
        }
        if (session.isGuest) {
            sendLine(session.fd, "Guest settings are not saved.");
            return;
        }
        state.users[session.username].quiet = false;
        saveState(state);
        sendLine(session.fd, "Enter nonquiet mode.");
    } else if (command == "block") {
        if (session.isGuest) {
            sendLine(session.fd, "Guest is only for registration, help, stats, who, and exit.");
            return;
        }
        if (rest.empty()) {
            sendLine(session.fd, "Usage: block <id>");
            return;
        }
        User &user = state.users[session.username];
        if (user.blocked.size() >= static_cast<std::size_t>(kMaxBlockCount) &&
            user.blocked.find(rest) == user.blocked.end()) {
            sendLine(session.fd, "Block list is full.");
            return;
        }
        user.blocked.insert(rest);
        saveState(state);
        sendLine(session.fd, "User " + rest + " blocked.");
    } else if (command == "unblock") {
        if (session.isGuest) {
            sendLine(session.fd, "Guest is only for registration, help, stats, who, and exit.");
            return;
        }
        if (rest.empty()) {
            sendLine(session.fd, "Usage: unblock <id>");
            return;
        }
        state.users[session.username].blocked.erase(rest);
        saveState(state);
        sendLine(session.fd, "User " + rest + " unblocked.");
    } else if (command == "listmail") {
        if (session.isGuest) {
            sendLine(session.fd, "Guest is only for registration, help, stats, who, and exit.");
            return;
        }
        User &user = state.users[session.username];
        if (user.mailbox.empty()) {
            sendLine(session.fd, "Your messages:");
            sendLine(session.fd, "  <empty>");
            return;
        }
        sendLine(session.fd, "Your messages:");
        for (std::vector<Mail>::const_iterator it = user.mailbox.begin(); it != user.mailbox.end(); ++it) {
            std::ostringstream out;
            std::string title = it->title;
            if (title.size() > 26) {
                title = title.substr(0, 26);
            }
            out << "  " << it->id << "  " << (it->isRead ? "Y" : "N") << "  "
                << it->from << "      " << "\"" << title << "\"";
            sendLine(session.fd, out.str());
        }
    } else if (command == "readmail") {
        if (session.isGuest) {
            sendLine(session.fd, "Guest is only for registration, help, stats, who, and exit.");
            return;
        }
        int id = std::atoi(rest.c_str());
        Mail *mail = findMail(state.users[session.username], id);
        if (mail == NULL) {
            sendLine(session.fd, "Message number invalid");
            return;
        }
        mail->isRead = true;
        saveState(state);
        sendLine(session.fd, "From: " + mail->from);
        sendLine(session.fd, "Title: " + mail->title);
        sendLine(session.fd, "");
        sendLine(session.fd, mail->body);
    } else if (command == "deletemail") {
        if (session.isGuest) {
            sendLine(session.fd, "Guest is only for registration, help, stats, who, and exit.");
            return;
        }
        int id = std::atoi(rest.c_str());
        User &user = state.users[session.username];
        bool erased = false;
        for (std::vector<Mail>::iterator it = user.mailbox.begin(); it != user.mailbox.end(); ++it) {
            if (it->id == id) {
                user.mailbox.erase(it);
                erased = true;
                break;
            }
        }
        if (!erased) {
            sendLine(session.fd, "Message number invalid");
            return;
        }
        saveState(state);
        sendLine(session.fd, "Message deleted.");
    } else if (command == "mail") {
        if (session.isGuest) {
            sendLine(session.fd, "Guest is only for registration, help, stats, who, and exit.");
            return;
        }
        std::istringstream in(rest);
        std::string target;
        in >> target;
        std::string title;
        std::getline(in, title);
        title = trim(title);
        if (target.empty() || title.empty()) {
            sendLine(session.fd, "Usage: mail <id> <title>");
            return;
        }
        if (state.users.find(target) == state.users.end()) {
            sendLine(session.fd, "No such user.");
            return;
        }
        if (userBlocks(state.users[target], session.username)) {
            sendLine(session.fd, "You cannot talk to " + target + ". You are blocked");
            return;
        }
        session.stage = STAGE_MAIL_BODY;
        session.composeTo = target;
        session.composeTitle = title;
        session.composeBuffer.clear();
        sendLine(session.fd, "Please input mail body, finishing with '.' at the beginning of a line");
    } else if (command == "info") {
        if (session.isGuest) {
            sendLine(session.fd, "Guest is only for registration, help, stats, who, and exit.");
            return;
        }
        state.users[session.username].info = rest;
        saveState(state);
        sendLine(session.fd, "User information updated.");
    } else if (command == "passwd") {
        if (session.isGuest) {
            sendLine(session.fd, "Guest is only for registration, help, stats, who, and exit.");
            return;
        }
        if (rest.empty()) {
            sendLine(session.fd, "Usage: passwd <new>");
            return;
        }
        state.users[session.username].password = rest;
        saveState(state);
        sendLine(session.fd, "Password updated.");
    } else if (command == "match") {
        if (session.isGuest) {
            sendLine(session.fd, "Guest is only for registration, help, stats, who, and exit.");
            return;
        }
        handleMatch(state, session, rest);
    } else if (command == "observe") {
        if (session.isGuest) {
            sendLine(session.fd, "Guest is only for registration, help, stats, who, and exit.");
            return;
        }
        int id = std::atoi(rest.c_str());
        Game *game = findGameById(state, id);
        if (game == NULL || game->finished) {
            sendLine(session.fd, "The game does not exist.");
            return;
        }
        removeObserverFromGames(state, session.username);
        game->observers.insert(session.username);
        session.observingGameId = id;
        sendLine(session.fd, "You are now observing the game.");
        showGameState(state, *game, session.username);
    } else if (command == "unobserve") {
        if (session.isGuest) {
            sendLine(session.fd, "Guest is only for registration, help, stats, who, and exit.");
            return;
        }
        removeObserverFromGames(state, session.username);
        session.observingGameId = -1;
        sendLine(session.fd, "You are not observing the game.");
    } else if (command == "game") {
        if (session.isGuest) {
            sendLine(session.fd, "Guest is only for registration, help, stats, who, and exit.");
            return;
        }
        bool any = false;
        int count = 0;
        for (std::vector<Game>::const_iterator it = state.games.begin(); it != state.games.end(); ++it) {
            if (it->finished) {
                continue;
            }
            any = true;
            count += 1;
        }
        if (any) {
            sendLine(session.fd, "Total " + std::to_string(count) + " game(s): ");
        }
        for (std::vector<Game>::const_iterator it = state.games.begin(); it != state.games.end(); ++it) {
            if (it->finished) {
                continue;
            }
            std::ostringstream out;
            out << "Game " << it->id << "(" << it->id << "): " << it->black << " .vs. " << it->white;
            sendLine(session.fd, out.str());
        }
        if (!any) {
            sendLine(session.fd, "No game is being played.");
        }
    } else if (command == "resign") {
        if (session.isGuest) {
            sendLine(session.fd, "Guest is only for registration, help, stats, who, and exit.");
            return;
        }
        Game *game = findActiveGameByPlayer(state, session.username);
        if (game == NULL) {
            sendLine(session.fd, "You are not playing a game.");
            return;
        }
        std::string winner = (game->black == session.username) ? game->white : game->black;
        finishGame(state, *game, winner, session.username, "resignation");
    } else if (command == "refresh") {
        if (session.isGuest) {
            sendLine(session.fd, "Guest is only for registration, help, stats, who, and exit.");
            return;
        }
        Game *game = findActiveGameByPlayer(state, session.username);
        if (game != NULL) {
            showGameState(state, *game, session.username);
            return;
        }
        if (session.observingGameId >= 0) {
            game = findGameById(state, session.observingGameId);
            if (game != NULL) {
                showGameState(state, *game, session.username);
                return;
            }
        }
        sendLine(session.fd, "Nothing to refresh.");
    } else if (command == "kibitz" || command == "'") {
        if (session.isGuest) {
            sendLine(session.fd, "Guest is only for registration, help, stats, who, and exit.");
            return;
        }
        if (rest.empty()) {
            sendLine(session.fd, "Usage: kibitz <msg>");
            return;
        }
        Game *game = NULL;
        if (session.observingGameId >= 0) {
            game = findGameById(state, session.observingGameId);
        }
        if (game == NULL) {
            game = findActiveGameByPlayer(state, session.username);
        }
        if (game == NULL) {
            sendLine(session.fd, "You are not observing the game.");
            return;
        }
        broadcastGame(state, *game, session.username, session.username + ": " + rest);
    } else if (command == "exit" || command == "quit") {
        session.closing = true;
        if (!session.isGuest && session.observingGameId >= 0 && findActiveGameByPlayer(state, session.username) == NULL) {
            sendLine(session.fd, "You are not in the room.");
        }
        sendGoodbye(session.fd);
    } else {
        sendLine(session.fd, "Command not supported.");
    }
}

// Stores a completed multiline mail message and notifies the recipient.
void finishMailComposition(ServerState &state, Session &session) {
    Mail mail;
    mail.id = state.nextMailId++;
    mail.from = session.username;
    mail.title = session.composeTitle;
    mail.body = session.composeBuffer;
    mail.isRead = false;
    mail.createdAt = std::time(NULL);
    state.users[session.composeTo].mailbox.push_back(mail);
    saveState(state);
    sendLine(session.fd, "Message sent");
    deliverToUser(state, session.composeTo, "A new message just arrived.");
    session.stage = STAGE_COMMAND;
    session.composeTo.clear();
    session.composeTitle.clear();
    session.composeBuffer.clear();
}

// Processes one input line according to login, command, or mail-entry state.
void handleLine(ServerState &state, Session &session, const std::string &line) {
    if (session.stage == STAGE_LOGIN_NAME) {
        session.pendingName = trim(line);
        if (session.pendingName.empty()) {
            session.pendingName = "guest";
        }
        if (lower(session.pendingName) == "guest") {
            session.username = "guest";
            session.isGuest = true;
            session.stage = STAGE_COMMAND;
            sendLine(session.fd, "");
            sendLine(session.fd, commandListText());
            sendLine(session.fd, "You login as a guest. The only command that you can use is ");
            sendLine(session.fd, "'register username password'");
            prompt(session);
            return;
        }
        session.stage = STAGE_LOGIN_PASSWORD;
        prompt(session);
        return;
    }
    if (session.stage == STAGE_LOGIN_PASSWORD) {
        std::string password = trim(line);
        std::map<std::string, User>::iterator it = state.users.find(session.pendingName);
        if (it == state.users.end() || it->second.password != password) {
            sendLine(session.fd, "Login failed!!");
            sendGoodbye(session.fd);
            session.closing = true;
            return;
        }
        if (state.onlineByUser.find(session.pendingName) != state.onlineByUser.end()) {
            sendLine(session.fd, "That user is already logged in.");
            sendGoodbye(session.fd);
            session.closing = true;
            return;
        }
        session.username = session.pendingName;
        session.pendingName.clear();
        session.isGuest = false;
        session.stage = STAGE_COMMAND;
        state.onlineByUser[session.username] = session.fd;
        int unread = 0;
        for (std::vector<Mail>::const_iterator mit = it->second.mailbox.begin();
             mit != it->second.mailbox.end(); ++mit) {
            if (!mit->isRead) {
                unread += 1;
            }
        }
        sendWelcomeBanner(session.fd);
        sendLine(session.fd, commandListText());
        if (unread == 0) {
            sendLine(session.fd, "You have no unread message.");
        } else {
            sendLine(session.fd, "You have " + std::to_string(unread) + " unread message(s).");
        }
        prompt(session);
        return;
    }
    if (session.stage == STAGE_MAIL_BODY) {
        if (line == ".") {
            finishMailComposition(state, session);
            prompt(session);
        } else {
            if (!session.composeBuffer.empty()) {
                session.composeBuffer += "\n";
            }
            session.composeBuffer += line;
        }
        return;
    }
    handleCommand(state, session, line);
    if (session.stage == STAGE_COMMAND && !session.closing) {
        session.promptCount += 1;
    }
    if (session.stage == STAGE_COMMAND && !session.closing) {
        prompt(session);
    }
}

// Creates the listening TCP socket used by the multiplexed server loop.
int createListenSocket(int port) {
    int serverFd = socket(AF_INET, SOCK_STREAM, 0);
    if (serverFd < 0) {
        return -1;
    }
    int opt = 1;
    setsockopt(serverFd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(static_cast<unsigned short>(port));

    if (bind(serverFd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0) {
        close(serverFd);
        return -1;
    }
    if (listen(serverFd, kListenBacklog) < 0) {
        close(serverFd);
        return -1;
    }
    return serverFd;
}

// Accepts a new client connection and sends the initial banner and prompt.
void acceptClient(ServerState &state, int serverFd) {
    sockaddr_in clientAddr;
    socklen_t clientLen = sizeof(clientAddr);
    int clientFd = accept(serverFd, reinterpret_cast<sockaddr *>(&clientAddr), &clientLen);
    if (clientFd < 0) {
        return;
    }
    Session session;
    session.fd = clientFd;
    state.sessionsByFd[clientFd] = session;
    sendServerBanner(clientFd);
    prompt(state.sessionsByFd[clientFd]);
}

// Enforces per-turn clocks for all active games once per select timeout.
void checkTimeouts(ServerState &state) {
    std::time_t now = std::time(NULL);
    for (std::vector<Game>::iterator it = state.games.begin(); it != state.games.end(); ++it) {
        if (it->finished) {
            continue;
        }
        if (static_cast<int>(now - it->lastMoveAt) >= currentPlayerTime(*it)) {
            std::string loser = currentPlayerName(*it);
            std::string winner = otherPlayerName(*it);
            finishGame(state, *it, winner, loser, "time");
        }
    }
    maybeSave(state);
}

}  // namespace

// Runs the single-process select loop for all client connections.
int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);

    int port = kDefaultPort;
    if (argc > 1) {
        port = std::atoi(argv[1]);
        if (port <= 0) {
            std::cerr << "Invalid port." << std::endl;
            return 1;
        }
    }

    ServerState state;
    loadState(state);

    int serverFd = createListenSocket(port);
    if (serverFd < 0) {
        std::perror("listen socket");
        return 1;
    }

    std::cout << "Server listening on port " << port << std::endl;
    while (true) {
        fd_set readfds;
        FD_ZERO(&readfds);
        FD_SET(serverFd, &readfds);
        int maxFd = serverFd;
        for (std::map<int, Session>::const_iterator it = state.sessionsByFd.begin();
             it != state.sessionsByFd.end(); ++it) {
            FD_SET(it->first, &readfds);
            if (it->first > maxFd) {
                maxFd = it->first;
            }
        }

        timeval timeout;
        timeout.tv_sec = 1;
        timeout.tv_usec = 0;
        int ready = select(maxFd + 1, &readfds, NULL, NULL, &timeout);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            std::perror("select");
            break;
        }

        if (FD_ISSET(serverFd, &readfds)) {
            acceptClient(state, serverFd);
        }

        std::vector<int> toClose;
        std::vector<int> fds;
        for (std::map<int, Session>::const_iterator it = state.sessionsByFd.begin();
             it != state.sessionsByFd.end(); ++it) {
            fds.push_back(it->first);
        }

        for (std::vector<int>::const_iterator fit = fds.begin(); fit != fds.end(); ++fit) {
            int fd = *fit;
            std::map<int, Session>::iterator sit = state.sessionsByFd.find(fd);
            if (sit == state.sessionsByFd.end()) {
                continue;
            }
            Session &session = sit->second;
            if (!FD_ISSET(fd, &readfds)) {
                if (session.closing) {
                    toClose.push_back(fd);
                }
                continue;
            }

            char buffer[kMaxLine];
            ssize_t nread = read(fd, buffer, sizeof(buffer));
            if (nread <= 0) {
                toClose.push_back(fd);
                continue;
            }

            session.buffer.append(buffer, buffer + nread);
            while (true) {
                std::string::size_type pos = session.buffer.find('\n');
                if (pos == std::string::npos) {
                    break;
                }
                std::string line = session.buffer.substr(0, pos);
                if (!line.empty() && line[line.size() - 1] == '\r') {
                    line.erase(line.size() - 1);
                }
                session.buffer.erase(0, pos + 1);
                handleLine(state, session, line);
                if (session.closing) {
                    toClose.push_back(fd);
                    break;
                }
            }
        }

        for (std::vector<int>::const_iterator it = toClose.begin(); it != toClose.end(); ++it) {
            closeSession(state, *it);
        }

        checkTimeouts(state);
    }

    saveState(state);
    close(serverFd);
    return 0;
}
