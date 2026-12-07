#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iostream>
#include <optional>
#include <poll.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#include "json.hpp"
#include "lichess.hpp"

namespace {

constexpr int kOpeningPlies = 10;
constexpr int kMoveTimeMilliseconds = 500;
volatile std::sig_atomic_t stop_requested = 0;

void handle_signal(int) {
    stop_requested = 1;
}

std::string trim(std::string value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        return {};
    }
    const auto last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

class Input {
public:
    std::optional<std::string> next() {
        if (!deferred_.empty()) {
            auto line = std::move(deferred_.front());
            deferred_.pop_front();
            return line;
        }
        while (ready_.empty() && !eof_) {
            read_from_stdin();
        }
        return pop();
    }

    void read_available() {
        read_from_stdin();
    }

    std::optional<std::string> pop() {
        if (ready_.empty()) {
            return std::nullopt;
        }
        auto line = std::move(ready_.front());
        ready_.pop_front();
        return line;
    }

    void defer(std::string line) {
        deferred_.push_back(std::move(line));
    }

    bool eof() const {
        return eof_ && ready_.empty();
    }

private:
    void read_from_stdin() {
        char bytes[4096];
        ssize_t count;
        do {
            count = ::read(STDIN_FILENO, bytes, sizeof(bytes));
        } while (count < 0 && errno == EINTR);

        if (count < 0) {
            throw std::runtime_error(std::string("failed to read stdin: ") +
                                     std::strerror(errno));
        }
        if (count == 0) {
            eof_ = true;
        } else {
            buffer_.append(bytes, static_cast<std::size_t>(count));
        }

        std::size_t newline;
        while ((newline = buffer_.find('\n')) != std::string::npos) {
            ready_.push_back(trim(buffer_.substr(0, newline)));
            buffer_.erase(0, newline + 1);
        }
        if (eof_ && !buffer_.empty()) {
            ready_.push_back(trim(std::move(buffer_)));
            buffer_.clear();
        }
    }

    std::string buffer_;
    std::deque<std::string> ready_;
    std::deque<std::string> deferred_;
    bool eof_ = false;
};

class Stockfish {
public:
    explicit Stockfish(const std::string& executable) {
        int to_engine[2];
        int from_engine[2];
        if (::pipe(to_engine) != 0) {
            throw std::runtime_error(std::string("failed to create engine pipes: ") +
                                     std::strerror(errno));
        }
        if (::pipe(from_engine) != 0) {
            const int error = errno;
            ::close(to_engine[0]);
            ::close(to_engine[1]);
            throw std::runtime_error(std::string("failed to create engine pipes: ") +
                                     std::strerror(error));
        }

        pid_ = ::fork();
        if (pid_ < 0) {
            const int error = errno;
            ::close(to_engine[0]);
            ::close(to_engine[1]);
            ::close(from_engine[0]);
            ::close(from_engine[1]);
            throw std::runtime_error(std::string("failed to start Stockfish: ") +
                                     std::strerror(error));
        }
        if (pid_ == 0) {
            ::dup2(to_engine[0], STDIN_FILENO);
            ::dup2(from_engine[1], STDOUT_FILENO);
            ::close(to_engine[0]);
            ::close(to_engine[1]);
            ::close(from_engine[0]);
            ::close(from_engine[1]);
            ::execlp(executable.c_str(), executable.c_str(), nullptr);
            std::cerr << "BotezGambit: could not start Stockfish at " << executable << ": "
                      << std::strerror(errno) << '\n';
            _exit(127);
        }

        ::close(to_engine[0]);
        ::close(from_engine[1]);
        input_fd_ = to_engine[1];
        output_fd_ = from_engine[0];
    }

    ~Stockfish() {
        if (input_fd_ >= 0) {
            constexpr char quit[] = "quit\n";
            ::write(input_fd_, quit, sizeof(quit) - 1);
            ::close(input_fd_);
        }
        if (output_fd_ >= 0) {
            ::close(output_fd_);
        }
        if (pid_ > 0) {
            int status;
            while (::waitpid(pid_, &status, 0) < 0 && errno == EINTR) {
            }
        }
    }

    Stockfish(const Stockfish&) = delete;
    Stockfish& operator=(const Stockfish&) = delete;

    void send(const std::string& command) {
        last_command_ = command;
        const std::string line = command + '\n';
        std::size_t sent = 0;
        while (sent < line.size()) {
            const ssize_t count =
                ::write(input_fd_, line.data() + sent, line.size() - sent);
            if (count < 0 && errno == EINTR) {
                continue;
            }
            if (count <= 0) {
                throw std::runtime_error(std::string("failed to write to Stockfish: ") +
                                         std::strerror(errno));
            }
            sent += static_cast<std::size_t>(count);
        }
    }

    std::string read_line() {
        while (ready_.empty()) {
            char bytes[4096];
            ssize_t count;
            do {
                count = ::read(output_fd_, bytes, sizeof(bytes));
            } while (count < 0 && errno == EINTR);
            if (count < 0) {
                throw std::runtime_error(std::string("failed to read from Stockfish: ") +
                                         std::strerror(errno));
            }
            if (count == 0) {
                std::string message = "Stockfish exited unexpectedly";
                int status = 0;
                const pid_t waited = ::waitpid(pid_, &status, WNOHANG);
                if (waited == pid_) {
                    pid_ = -1;
                    if (WIFEXITED(status)) {
                        message += " with exit code " + std::to_string(WEXITSTATUS(status));
                    } else if (WIFSIGNALED(status)) {
                        message += " after signal " + std::to_string(WTERMSIG(status));
                    }
                }
                if (!last_command_.empty()) {
                    constexpr std::size_t command_limit = 80;
                    const auto command = last_command_.substr(0, command_limit);
                    message += " after UCI command '" + command +
                               (last_command_.size() > command_limit ? "..." : "") + "'";
                }
                throw std::runtime_error(message);
            }
            buffer_.append(bytes, static_cast<std::size_t>(count));
            split_lines();
        }
        auto line = std::move(ready_.front());
        ready_.pop_front();
        return line;
    }

    std::vector<std::string> read_available() {
        std::vector<std::string> lines;
        char bytes[4096];
        ssize_t count;
        do {
            count = ::read(output_fd_, bytes, sizeof(bytes));
        } while (count < 0 && errno == EINTR);
        if (count > 0) {
            buffer_.append(bytes, static_cast<std::size_t>(count));
            split_lines();
            while (!ready_.empty()) {
                lines.push_back(std::move(ready_.front()));
                ready_.pop_front();
            }
        } else if (count == 0) {
            engine_eof_ = true;
        } else {
            throw std::runtime_error(std::string("failed to read from Stockfish: ") +
                                     std::strerror(errno));
        }
        return lines;
    }

    int output_fd() const {
        return output_fd_;
    }

    bool engine_eof() const {
        return engine_eof_;
    }

private:
    void split_lines() {
        std::size_t newline;
        while ((newline = buffer_.find('\n')) != std::string::npos) {
            ready_.push_back(trim(buffer_.substr(0, newline)));
            buffer_.erase(0, newline + 1);
        }
    }

    pid_t pid_ = -1;
    int input_fd_ = -1;
    int output_fd_ = -1;
    std::string buffer_;
    std::deque<std::string> ready_;
    std::string last_command_;
    bool engine_eof_ = false;
};

struct Board {
    bool white_to_move = true;
    int fullmove = 1;
    std::vector<char> squares = std::vector<char>(64, '.');

    std::optional<int> queen_square(bool white) const {
        const char queen = white ? 'Q' : 'q';
        for (int square = 0; square < 64; ++square) {
            if (squares[static_cast<std::size_t>(square)] == queen) {
                return square;
            }
        }
        return std::nullopt;
    }
};

std::optional<Board> parse_fen(const std::string& fen) {
    std::istringstream input(fen);
    std::string placement;
    std::string active_color;
    std::string castling;
    std::string en_passant;
    int halfmove = 0;
    Board board;
    if (!(input >> placement >> active_color >> castling >> en_passant >> halfmove >>
          board.fullmove) ||
        (active_color != "w" && active_color != "b") || board.fullmove < 1) {
        return std::nullopt;
    }
    board.white_to_move = active_color == "w";

    int rank = 7;
    int file = 0;
    for (char piece : placement) {
        if (piece == '/') {
            if (file != 8 || rank == 0) {
                return std::nullopt;
            }
            --rank;
            file = 0;
        } else if (piece >= '1' && piece <= '8') {
            file += piece - '0';
            if (file > 8) {
                return std::nullopt;
            }
        } else if (std::string("pnbrqkPNBRQK").find(piece) != std::string::npos) {
            if (file >= 8) {
                return std::nullopt;
            }
            board.squares[static_cast<std::size_t>(rank * 8 + file)] = piece;
            ++file;
        } else {
            return std::nullopt;
        }
    }
    if (rank != 0 || file != 8) {
        return std::nullopt;
    }
    return board;
}

std::optional<int> position_ply(const std::string& position) {
    std::istringstream input(position);
    std::string keyword;
    std::string kind;
    if (!(input >> keyword >> kind) || keyword != "position") {
        return std::nullopt;
    }

    int ply = 0;
    std::string token;
    if (kind == "startpos") {
        while (input >> token) {
            if (token == "moves") {
                while (input >> token) {
                    ++ply;
                }
                break;
            }
        }
        return ply;
    }
    if (kind != "fen") {
        return std::nullopt;
    }

    std::string fen;
    for (int field = 0; field < 6; ++field) {
        if (!(input >> token)) {
            return std::nullopt;
        }
        if (!fen.empty()) {
            fen += ' ';
        }
        fen += token;
    }
    const auto board = parse_fen(fen);
    if (!board) {
        return std::nullopt;
    }
    ply = (board->fullmove - 1) * 2 + (board->white_to_move ? 0 : 1);
    while (input >> token) {
        if (token == "moves") {
            while (input >> token) {
                ++ply;
            }
            break;
        }
    }
    return ply;
}

std::string fen_from_debug(Stockfish& engine) {
    engine.send("d");
    for (;;) {
        const auto line = engine.read_line();
        constexpr char prefix[] = "Fen: ";
        if (line.rfind(prefix, 0) == 0) {
            return line.substr(sizeof(prefix) - 1);
        }
    }
}

std::vector<std::string> legal_moves(Stockfish& engine) {
    engine.send("go perft 1");
    std::vector<std::string> moves;
    for (;;) {
        const auto line = engine.read_line();
        if (line.rfind("Nodes searched:", 0) == 0) {
            return moves;
        }
        std::istringstream fields(line);
        std::string move;
        if (fields >> move && !move.empty() && move.back() == ':') {
            move.pop_back();
            if (move.size() == 4 || move.size() == 5) {
                moves.push_back(std::move(move));
            }
        }
    }
}

std::string destination(const std::string& move) {
    return move.size() >= 4 ? move.substr(2, 2) : std::string{};
}

std::string square_name(int square) {
    std::string name(2, ' ');
    name[0] = static_cast<char>('a' + square % 8);
    name[1] = static_cast<char>('1' + square / 8);
    return name;
}

std::string append_move(const std::string& position, const std::string& move) {
    if (position.find(" moves ") == std::string::npos) {
        return position + " moves " + move;
    }
    return position + " " + move;
}

bool has_go_flag(const std::string& command, const std::string& flag) {
    std::istringstream input(command);
    std::string token;
    while (input >> token) {
        if (token == flag) {
            return true;
        }
    }
    return false;
}

void set_full_strength(Stockfish& engine) {
    engine.send("setoption name UCI_LimitStrength value false");
    engine.send("setoption name Skill Level value 20");
}

std::optional<std::string> opening_blunder(Stockfish& engine,
                                           const std::string& position) {
    const auto ply = position_ply(position);
    if (!ply || *ply >= kOpeningPlies) {
        return std::nullopt;
    }

    const auto current_board = parse_fen(fen_from_debug(engine));
    if (!current_board) {
        throw std::runtime_error("Stockfish returned an invalid FEN for the current position");
    }
    const auto queen_square = current_board->queen_square(current_board->white_to_move);
    if (!queen_square) {
        return std::nullopt;
    }
    for (const auto& move : legal_moves(engine)) {
        const auto candidate = append_move(position, move);
        engine.send(candidate);
        const auto candidate_board = parse_fen(fen_from_debug(engine));
        if (!candidate_board) {
            throw std::runtime_error("Stockfish returned an invalid FEN after a candidate move");
        }
        const bool mover_is_white = !candidate_board->white_to_move;
        const auto candidate_queen = candidate_board->queen_square(mover_is_white);
        if (!candidate_queen) {
            continue;
        }

        const auto queen_name = square_name(*candidate_queen);
        const auto opponent_moves = legal_moves(engine);
        const bool queen_can_be_captured =
            std::any_of(opponent_moves.begin(), opponent_moves.end(),
                        [&](const std::string& reply) { return destination(reply) == queen_name; });
        if (queen_can_be_captured) {
            engine.send(position);
            return move;
        }
    }
    engine.send(position);
    return std::nullopt;
}

std::optional<std::string> black_opening_fallback(Stockfish& engine,
                                                  const std::string& position) {
    const auto ply = position_ply(position);
    if (!ply || *ply >= kOpeningPlies) {
        return std::nullopt;
    }

    const auto board = parse_fen(fen_from_debug(engine));
    if (!board) {
        throw std::runtime_error("Stockfish returned an invalid FEN for the current position");
    }
    if (board->white_to_move) {
        return std::nullopt;
    }
    const auto queen_square = board->queen_square(false);
    if (!queen_square) {
        return std::nullopt;
    }

    const auto queen_name = square_name(*queen_square);
    const auto legal = legal_moves(engine);
    for (const auto& move : legal) {
        if (move.substr(0, 2) != queen_name) {
            return move;
        }
    }
    return std::nullopt;
}

bool start_search(Stockfish& engine, const std::string& command, Input& input) {
    set_full_strength(engine);
    engine.send(command);

    bool stop_sent = false;
    bool quit_requested = false;
    const bool perft = has_go_flag(command, "perft");
    const auto process_input = [&]() {
        while (auto line = input.pop()) {
            if (*line == "stop" || *line == "ponderhit" || *line == "quit") {
                engine.send(*line);
                stop_sent = stop_sent || *line == "stop" || *line == "quit";
                quit_requested = quit_requested || *line == "quit";
            } else if (*line == "isready") {
                std::cout << "readyok\n" << std::flush;
            } else {
                input.defer(std::move(*line));
            }
        }
        if (input.eof() && !stop_sent) {
            engine.send("stop");
            stop_sent = true;
        }
    };

    for (;;) {
        process_input();
        pollfd descriptors[2] = {
            {engine.output_fd(), POLLIN | POLLHUP, 0},
            {STDIN_FILENO, POLLIN | POLLHUP, 0},
        };
        const int result = ::poll(descriptors, 2, -1);
        if (result < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw std::runtime_error(std::string("poll failed: ") + std::strerror(errno));
        }

        if (descriptors[0].revents & (POLLIN | POLLHUP)) {
            for (const auto& line : engine.read_available()) {
                std::cout << line << '\n' << std::flush;
                if (line.rfind("bestmove ", 0) == 0 ||
                    (perft && line.rfind("Nodes searched:", 0) == 0)) {
                    return quit_requested;
                }
            }
            if (engine.engine_eof()) {
                return quit_requested;
            }
        }

        if (descriptors[1].revents & (POLLIN | POLLHUP)) {
            input.read_available();
        }
    }
}

void uci_handshake(Stockfish& engine) {
    engine.send("uci");
    std::vector<std::string> options;
    for (;;) {
        const auto line = engine.read_line();
        if (line == "uciok") {
            break;
        }
        if (line.rfind("option ", 0) == 0) {
            options.push_back(line);
        }
    }

    std::cout << "id name BotezGambit\n"
              << "id author Felix Song\n";
    for (const auto& option : options) {
        std::cout << option << '\n';
    }
    std::cout << "uciok\n" << std::flush;
}

void engine_handshake(Stockfish& engine) {
    engine.send("uci");
    while (engine.read_line() != "uciok") {
    }
    engine.send("isready");
    while (engine.read_line() != "readyok") {
    }
}

bool valid_uci_moves(const std::string& moves, int& count) {
    std::istringstream input(moves);
    std::string move;
    count = 0;
    while (input >> move) {
        if ((move.size() != 4 && move.size() != 5) ||
            move[0] < 'a' || move[0] > 'h' || move[2] < 'a' || move[2] > 'h' ||
            move[1] < '1' || move[1] > '8' || move[3] < '1' || move[3] > '8' ||
            (move.size() == 5 && move[4] != 'q' && move[4] != 'r' &&
             move[4] != 'b' && move[4] != 'n')) {
            return false;
        }
        ++count;
    }
    return true;
}

std::optional<std::string> forced_opening_move(Stockfish& engine,
                                               const std::string& position) {
    std::istringstream input(position);
    std::string keyword;
    std::string kind;
    if (!(input >> keyword >> kind) || keyword != "position" || kind != "startpos") {
        return std::nullopt;
    }

    std::vector<std::string> moves;
    std::string token;
    if (input >> token) {
        if (token != "moves") {
            return std::nullopt;
        }
        while (input >> token) {
            moves.push_back(token);
        }
    }
    for (const auto& move : moves) {
        int move_count = 0;
        if (!valid_uci_moves(move, move_count) || move_count != 1) {
            return std::nullopt;
        }
    }

    std::vector<std::string> targets;
    if (moves.empty()) {
        targets = {"e2e4"};
    } else if (moves.size() == 2 && moves[0] == "e2e4") {
        targets = {"d1h5"};
    } else if (moves.size() == 4 && moves[0] == "e2e4" && moves[2] == "d1h5") {
        targets = {"h5f7"};
    } else if (moves.size() == 1) {
        targets = {"e7e6"};
    } else if (moves.size() == 3 && moves[1] == "e7e6") {
        targets = {"d8h4", "d8g5", "d8f6"};
    } else {
        return std::nullopt;
    }

    const auto legal = legal_moves(engine);
    for (const auto& target : targets) {
        if (std::find(legal.begin(), legal.end(), target) != legal.end()) {
            return target;
        }
    }
    return std::nullopt;
}

std::string uci_position(const std::string& moves) {
    return moves.empty() ? "position startpos" : "position startpos moves " + moves;
}

std::string game_go_command() {
    return "go movetime " + std::to_string(kMoveTimeMilliseconds);
}

std::string engine_best_move(Stockfish& engine, const std::string& command) {
    engine.send(command);
    for (;;) {
        const auto line = engine.read_line();
        if (line.rfind("bestmove ", 0) == 0) {
            std::istringstream fields(line);
            std::string keyword;
            std::string move;
            fields >> keyword >> move;
            if (move.empty() || move == "(none)" || move == "0000") {
                throw std::runtime_error("Stockfish returned no legal move");
            }
            return move;
        }
    }
}

bool play_game_state(Stockfish& engine, lichess::Client& client,
                     const std::string& game_id, const std::string& state,
                     bool bot_is_white) {
    const auto status = json::string_field(state, "status");
    if (!status) {
        throw std::runtime_error("Lichess game state omitted its status");
    }
    if (*status != "started") {
        return false;
    }

    const auto moves = json::string_field(state, "moves").value_or("");
    int ply = 0;
    if (!valid_uci_moves(moves, ply)) {
        throw std::runtime_error("Lichess returned an invalid UCI move list");
    }
    if ((ply % 2 == 0) != bot_is_white) {
        return true;
    }

    const auto position = uci_position(moves);
    engine.send(position);
    set_full_strength(engine);
    std::string move;
    if (const auto forced = forced_opening_move(engine, position)) {
        move = *forced;
    } else if (const auto blunder = opening_blunder(engine, position)) {
        move = *blunder;
    } else if (const auto fallback = black_opening_fallback(engine, position)) {
        move = *fallback;
    } else {
        engine.send(position);
        move = engine_best_move(engine, game_go_command());
    }

    std::cerr << "Lichess game " << game_id << ": " << move << '\n';
    client.request("POST", "/api/bot/game/" + game_id + "/move/" + move);
    return true;
}

void play_game(lichess::Client& client, const std::string& engine_executable,
               const std::string& game_id, const std::string& username) {
    Stockfish engine(engine_executable);
    engine_handshake(engine);
    engine.send("ucinewgame");

    bool bot_is_white = false;
    bool color_known = false;
    bool finished = false;
    while (!finished && !stop_requested) {
        const auto result = client.stream(
            "/api/bot/game/stream/" + game_id,
            [&](const std::string& line) {
                const auto type = json::string_field(line, "type");
                if (type && *type == "gameFull") {
                    const auto variant = json::object_field(line, "variant");
                    if (!variant || json::string_field(*variant, "key") != "standard") {
                        throw std::runtime_error("only standard chess games are supported");
                    }
                    const auto initial_fen =
                        json::string_field(line, "initialFen").value_or("startpos");
                    if (initial_fen != "startpos") {
                        throw std::runtime_error(
                            "custom starting positions are not supported");
                    }
                    const auto white = json::object_field(line, "white");
                    const auto black = json::object_field(line, "black");
                    if (!white || !black) {
                        throw std::runtime_error("Lichess game stream omitted player details");
                    }
                    auto white_id = json::string_field(*white, "id").value_or("");
                    auto black_id = json::string_field(*black, "id").value_or("");
                    std::transform(white_id.begin(), white_id.end(), white_id.begin(),
                                   [](unsigned char c) { return std::tolower(c); });
                    std::transform(black_id.begin(), black_id.end(), black_id.begin(),
                                   [](unsigned char c) { return std::tolower(c); });
                    if (white_id == username) {
                        bot_is_white = true;
                    } else if (black_id == username) {
                        bot_is_white = false;
                    } else {
                        throw std::runtime_error("Lichess game does not include this bot");
                    }
                    color_known = true;
                    const auto state = json::object_field(line, "state");
                    if (!state) {
                        throw std::runtime_error("Lichess game stream omitted its initial state");
                    }
                    if (!play_game_state(engine, client, game_id, *state, bot_is_white)) {
                        finished = true;
                        return false;
                    }
                } else if (type && *type == "gameState") {
                    if (!color_known) {
                        throw std::runtime_error("received game state before game details");
                    }
                    if (!play_game_state(engine, client, game_id, line, bot_is_white)) {
                        finished = true;
                        return false;
                    }
                }
                return true;
            },
            [] { return stop_requested != 0; });

        if (!result.error.empty()) {
            throw std::runtime_error("Lichess game stream: " + result.error);
        }
        if (result.status == 429) {
            std::cerr << "Lichess rate-limited the game stream; retrying shortly\n";
            std::this_thread::sleep_for(std::chrono::seconds(10));
            continue;
        }
        if (result.status >= 400) {
            throw std::runtime_error("Lichess game stream returned HTTP " +
                                     std::to_string(result.status));
        }
        if (finished || stop_requested) {
            return;
        }
        if (result.code != CURLE_OK && !result.stopped) {
            std::cerr << "Lichess game stream disconnected; reconnecting\n";
        }
        std::this_thread::sleep_for(std::chrono::seconds(2));
    }
}

void verify_stockfish(const std::string& engine_executable) {
    Stockfish engine(engine_executable);
    engine_handshake(engine);
}

struct Options {
    std::string engine = "stockfish";
    bool lichess = false;
    bool help = false;
};

Options parse_options(int argc, char** argv) {
    Options options;
    bool engine_was_set = false;
    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        if (argument == "--engine" && i + 1 < argc && !engine_was_set) {
            options.engine = argv[++i];
            engine_was_set = true;
        } else if (argument == "--lichess") {
            options.lichess = true;
        } else if (argument == "--help" || argument == "-h") {
            options.help = true;
        } else {
            throw std::runtime_error(
                "usage: botez-gambit [--engine /path/to/stockfish] [--lichess]");
        }
    }
    if (const char* path = std::getenv("STOCKFISH_PATH"); path && !engine_was_set) {
        options.engine = path;
    }
    if (options.engine.empty()) {
        throw std::runtime_error("Stockfish executable path cannot be empty");
    }
    return options;
}

void run_lichess(const std::string& token, const std::string& engine_executable) {
    verify_stockfish(engine_executable);
    std::cerr << "Stockfish engine is ready\n";
    lichess::Client client(token);
    const auto account = client.request("GET", "/api/account");
    auto username = json::string_field(account.body, "id");
    const auto title = json::string_field(account.body, "title");
    if (!username) {
        throw std::runtime_error("Lichess account response did not include an account ID");
    }
    std::transform(username->begin(), username->end(), username->begin(),
                   [](unsigned char c) { return std::tolower(c); });
    if (!title || *title != "BOT") {
        throw std::runtime_error(
            "this Lichess account is not a BOT account; upgrade it before connecting");
    }
    std::cerr << "Connected to Lichess as bot " << *username << '\n';

    std::atomic<bool> game_reserved{false};
    std::atomic<bool> game_active{false};
    std::string reserved_challenge_id;
    std::thread game_worker;

    while (!stop_requested) {
        const auto result = client.stream(
            "/api/stream/event",
            [&](const std::string& line) {
                const auto type = json::string_field(line, "type");
                if (!type) {
                    return true;
                }
                if (*type == "challengeCanceled" || *type == "challengeDeclined") {
                    const auto challenge = json::object_field(line, "challenge");
                    const auto challenge_id =
                        challenge ? json::string_field(*challenge, "id") : std::nullopt;
                    if (challenge_id && *challenge_id == reserved_challenge_id &&
                        !game_active.load()) {
                        reserved_challenge_id.clear();
                        game_reserved.store(false);
                    }
                    return true;
                }
                if (*type == "challenge") {
                    const auto challenge = json::object_field(line, "challenge");
                    if (!challenge) {
                        return true;
                    }
                    const auto status = json::string_field(*challenge, "status");
                    const auto challenge_id = json::string_field(*challenge, "id");
                    if (status && (*status == "canceled" || *status == "declined" ||
                                   *status == "expired") &&
                        challenge_id && *challenge_id == reserved_challenge_id &&
                        !game_active.load()) {
                        reserved_challenge_id.clear();
                        game_reserved.store(false);
                        return true;
                    }
                    if (status != "created") {
                        return true;
                    }
                    const auto variant = json::object_field(*challenge, "variant");
                    if (!variant || json::string_field(*variant, "key") != "standard") {
                        return true;
                    }
                    if (json::string_field(*challenge, "initialFen").value_or("startpos") !=
                        "startpos") {
                        return true;
                    }
                    if (!challenge_id) {
                        throw std::runtime_error("Lichess challenge event omitted its ID");
                    }
                    bool available = false;
                    if (!game_reserved.compare_exchange_strong(available, true)) {
                        return true;
                    }
                    reserved_challenge_id = *challenge_id;
                    try {
                        client.request("POST", "/api/challenge/" + *challenge_id + "/accept");
                        std::cerr << "Accepted standard challenge " << *challenge_id << '\n';
                    } catch (const std::exception& error) {
                        reserved_challenge_id.clear();
                        game_reserved.store(false);
                        std::cerr << "Could not accept challenge " << *challenge_id << ": "
                                  << error.what() << '\n';
                    }
                } else if (*type == "gameStart") {
                    const auto game = json::object_field(line, "game").value_or(line);
                    auto game_id = json::string_field(game, "id");
                    if (!game_id) {
                        game_id = json::string_field(line, "gameId");
                    }
                    if (!game_id) {
                        throw std::runtime_error("Lichess game event omitted its ID");
                    }
                    if (game_worker.joinable()) {
                        if (game_active.load()) {
                            std::cerr << "Ignoring concurrent Lichess game " << *game_id
                                      << '\n';
                            return true;
                        }
                        game_worker.join();
                    }
                    bool available = false;
                    if (!game_reserved.compare_exchange_strong(available, true) &&
                        !game_reserved.load()) {
                        return true;
                    }
                    game_active.store(true);
                    try {
                        game_worker = std::thread([&, game_id = *game_id] {
                            try {
                                play_game(client, engine_executable, game_id, *username);
                            } catch (const std::exception& error) {
                                std::cerr << "Lichess game " << game_id << " failed: "
                                          << error.what() << '\n';
                            }
                            game_active.store(false);
                            game_reserved.store(false);
                        });
                    } catch (const std::exception&) {
                        game_active.store(false);
                        game_reserved.store(false);
                        throw;
                    }
                    std::cerr << "Started Lichess game " << *game_id << '\n';
                }
                return true;
            },
            [] { return stop_requested != 0; });

        if (result.status == 401 || result.status == 403) {
            throw std::runtime_error(
                "Lichess event stream rejected the token; check the bot:play scope");
        }
        if (result.status >= 400 && result.status < 500 && result.status != 429) {
            throw std::runtime_error("Lichess event stream returned HTTP " +
                                     std::to_string(result.status));
        }
        if (!result.error.empty()) {
            std::cerr << "Lichess event stream: " << result.error << '\n';
        } else if (result.status >= 400) {
            std::cerr << "Lichess event stream returned HTTP " << result.status << '\n';
        } else if (result.code != CURLE_OK && !result.stopped && !stop_requested) {
            std::cerr << "Lichess event stream disconnected; reconnecting\n";
        }
        if (!stop_requested) {
            std::this_thread::sleep_for(
                std::chrono::seconds(result.status == 429 ? 10 : 2));
        }
    }
    if (game_worker.joinable()) {
        game_worker.join();
    }
}

}  // namespace

int main(int argc, char** argv) {
    std::signal(SIGPIPE, SIG_IGN);
    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);
    try {
        const auto options = parse_options(argc, argv);
        if (options.help) {
            std::cout << "Usage: botez-gambit [--engine /path/to/stockfish] [--lichess]\n";
            return 0;
        }
        if (options.lichess) {
            const char* token = std::getenv("LICHESS_TOKEN");
            if (!token || *token == '\0') {
                throw std::runtime_error(
                    "--lichess requires LICHESS_TOKEN to be set in the environment");
            }
            const auto curl_result = curl_global_init(CURL_GLOBAL_DEFAULT);
            if (curl_result != CURLE_OK) {
                throw std::runtime_error(std::string("could not initialize libcurl: ") +
                                         curl_easy_strerror(curl_result));
            }
            struct CurlCleanup {
                ~CurlCleanup() {
                    curl_global_cleanup();
                }
            } curl_cleanup;
            run_lichess(token, options.engine);
            return 0;
        }

        Stockfish engine(options.engine);
        Input input;
        std::string position = "position startpos";

        while (auto line = input.next()) {
            if (line->empty()) {
                continue;
            }
            if (*line == "uci") {
                uci_handshake(engine);
            } else if (*line == "isready") {
                engine.send(*line);
                for (;;) {
                    const auto response = engine.read_line();
                    if (response == "readyok") {
                        std::cout << "readyok\n" << std::flush;
                        break;
                    }
                }
            } else if (line->rfind("position ", 0) == 0) {
                position = *line;
                engine.send(*line);
            } else if (line->rfind("go", 0) == 0) {
                const bool policy_compatible =
                    !has_go_flag(*line, "ponder") && !has_go_flag(*line, "infinite") &&
                    !has_go_flag(*line, "perft") && !has_go_flag(*line, "searchmoves");
                if (policy_compatible) {
                    set_full_strength(engine);
                    if (const auto move = forced_opening_move(engine, position)) {
                        std::cout << "bestmove " << *move << '\n' << std::flush;
                        continue;
                    }
                    if (const auto move = opening_blunder(engine, position)) {
                        std::cout << "bestmove " << *move << '\n' << std::flush;
                        continue;
                    }
                    if (const auto move = black_opening_fallback(engine, position)) {
                        std::cout << "bestmove " << *move << '\n' << std::flush;
                        continue;
                    }
                }
                const auto search_command =
                    policy_compatible ? game_go_command() : *line;
                if (start_search(engine, search_command, input)) {
                    break;
                }
            } else if (*line == "quit") {
                break;
            } else {
                engine.send(*line);
            }
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "BotezGambit: " << error.what() << '\n';
        return 1;
    }
}
