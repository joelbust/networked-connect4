# Online Tic-Tac-Toe Server

This project implements a telnet-friendly online tic-tac-toe server in C++ using low-level socket APIs and a single `select()`-based event loop.

## Build


make


## Run

./ttt_server 55555

If no port is provided, the server uses 55555`.

## Login / Registration

- Login prompt appears immediately on connect.
- Press Enter at username (guest): or type guest to enter the guest account.
- While logged in as guest, use register <name> <pwd> to create a new account.
- Registered users login with their username and password.

## Implemented Features

- Persistent registered accounts, user info, quiet mode, blocked users, ratings, win/loss stats, and mailbox contents
- who, stats, help, ?
- tell, shout, quiet, nonquiet, block, unblock
- mail, listmail, readmail, deletemail
- match, reciprocal match acceptance, game, observe, unobserve
- Tic-tac-toe play with A1..C3, refresh, resign
- Observer/player kibitz and '
- Time tracking with loss on time
- Disconnect handling with loss by default

## Mail Entry

mail <id> <title> enters a message composition mode. Type the mail body on one or more lines and finish with a single period:

mail bob hello
This is line one.
This is line two.
.

## Files

- server.cpp: main server implementation
- server_data.db: created automatically for persistence
- Makefile: build rules

## Demo Instructions

1. Start the server in one terminal.
- Run: ./ttt_server 55555

2. Open three telnet clients in separate terminals.
- Run: telnet localhost 55555

3. Create demo accounts from the guest login.
- In the first telnet session, login as guest and run: register alice pass1
- In the second telnet session, login as guest and run: register bob pass2
- In the third telnet session, login as guest and run: register charlie pass3

4. Login with the registered users.
- Login as alice in the first session
- Login as bob in the second session
- Login as charlie in the third session

5. Show user and messaging features.
- From alice: who
- From alice: stats
- From alice: stats bob
- From alice: tell bob hello
- From alice: shout hello everyone
- From bob: quiet
- From alice: shout this should not reach bob
- From bob: nonquiet
- From bob: block alice
- From alice: tell bob blocked message
- From bob: unblock alice

6. Show mail features.
- From alice: mail bob demo
- Type two short lines for the message body
- End the mail with a single . on its own line
- From bob: listmail
- From bob: readmail 1
- From bob: deletemail 1

7. Start and play a game.
- From alice: match bob b 60
- From bob: match alice w 60
- From alice: A1
- From bob: B1
- From alice: A2
- From bob: B2

8. Show observe, kibitz, and refresh.
- From charlie: game
- From charlie: observe 1
- From charlie: kibitz nice move
- From bob or alice: refresh

9. Finish the game.
- From alice: A3
- This demonstrates move handling, win detection, and updated stats

10. Show resign or disconnect handling with a second game.
- Start another match between alice and bob
- Use resign from one player
- Or close one telnet window to demonstrate disconnect loss

11. Show persistent account changes.
- From bob: info my name is bob
- From bob: passwd pass2new
- Exit and login again with the new password

12. End the demo.
- From each session: exit

## Known Limitations

- Match requests are kept in memory only until the server exits.
- Finished games are retained in memory during runtime but not persisted across restarts.
- The server rejects duplicate named logins rather than supporting multi-login edge cases.
- This implementation chooses reasonable behavior for unspecified edge cases.
