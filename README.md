# BotezGambit-bot

A UCI chess engine wrapper that, as White, tries `e4`, `Qh5`, and `Qxf7` on its
first three turns, then plays with Stockfish at full strength. If an opponent's
reply makes one of those moves illegal, it falls back to its early-queen-blunder
policy. It can also run as a Lichess bot through the Lichess Bot API.

## Requirements

- A POSIX-compatible system
- CMake 3.16+ and a C++17 compiler
- libcurl development files
- A Stockfish 19 executable

## Build

```sh
cmake -S . -B build
cmake --build build
```

## Run

Start the wrapper with the path to your Stockfish executable:

```sh
./build/botez-gambit --engine /path/to/stockfish
```

You can also set `STOCKFISH_PATH` and omit `--engine`:

```sh
STOCKFISH_PATH=/path/to/stockfish ./build/botez-gambit
```

Add the wrapper executable to a chess GUI as a UCI engine. As White, it first
tries `e2e4`, `d1h5`, and `h5f7` on its first three turns, checking legality
against the opponent's replies. If the sequence is interrupted, it tries to
leave its queen legally capturable during the first 10 plies. As Black, it
opens the queen's diagonal with `...e6`, moves the queen toward `h4` as soon as
legal, and avoids moving it again when no immediate capture is available.
After the opening, or once the queen is gone, it forwards searches to Stockfish
with a fixed 500 ms search limit per move. The limit overrides the GUI's or
Lichess's clock settings. Searches use Stockfish's maximum skill setting and
disable its strength limiter. Forced opening moves are played immediately; UCI
analysis commands such as `go infinite` retain their requested behavior.

## Connect to Lichess

Create a Lichess API token with the `bot:play` scope and upgrade an eligible
account to a BOT account using the [Lichess Bot API](https://lichess.org/api#tag/Bot/operation/botAccountUpgrade).
Account upgrades are irreversible. The account must meet Lichess's upgrade
requirements before it can be used as a bot.

Enter the token without echoing it, then start the client in the same terminal:

```sh
read -rsp "Lichess token: " LICHESS_TOKEN; printf '\n'; export LICHESS_TOKEN
./build/botez-gambit --engine /path/to/stockfish --lichess
```

The client verifies that the account is already a BOT account, listens for
Lichess events, and automatically accepts standard-chess challenges when it is
not playing a game. It supports one game at a time. The token is read from the
`LICHESS_TOKEN` environment variable and is never written to the repository.
