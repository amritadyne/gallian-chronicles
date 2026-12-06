#include "profile.hpp"
#include "system.hpp"

#include "app_paths.hpp"
#include "corpus_library.hpp"

#include "adhoc/client.hpp"
#include "adhoc/discovery.hpp"
#include "adhoc/server.hpp"
#include "adhoc/session.hpp"

#include "profile.hpp"
#include "install/installer.hpp"
#include "install/user_data.hpp"
#include "audio/soundtrack_import_run.hpp"
#include "gpu/ge_state.hpp"
#include "kernel/kernel.hpp"

#include "psprecomp/common.hpp"
#include "psprecomp/elf32.hpp"
#include "psprecomp/interpreter.hpp"
#include "psprecomp/runtime.hpp"
#include "psprecomp/sha256.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <limits>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#if defined(__linux__)
#include <sys/resource.h>
#include <unistd.h>
#endif

namespace {

// configs/nids.csv, compiled in (see tools/embed_nids.cmake), so the program
// needs nothing from the checkout it was built in.
struct EmbeddedNid {
    const char *library;
    std::uint32_t nid;
    const char *name;
};
constexpr EmbeddedNid kEmbeddedNids[] = {
#include "nid_table.inc"
};

#if defined(__linux__) && !defined(PORTABLEKIT_ANDROID_APP)
// Chained AOT calls nest native frames deeply and need the 64 MiB stack the
// other platforms get from their linker. ELF has no such option: the main
// thread's stack is sized by RLIMIT_STACK when the program starts, so raise the
// limit and start again once. A launcher that already ran `ulimit -s 65536`
// never gets here.
void ensure_main_stack(char **argv) {
    constexpr rlim_t kWanted = 64ull * 1024u * 1024u;
    const std::string marker = portablekit::env_name("STACK_RAISED");
    rlimit limit{};
    if (getrlimit(RLIMIT_STACK, &limit) != 0) return;
    if (limit.rlim_cur == RLIM_INFINITY || limit.rlim_cur >= kWanted) return;
    if (std::getenv(marker.c_str()) != nullptr) return;
    const rlim_t target = limit.rlim_max == RLIM_INFINITY || limit.rlim_max >= kWanted ? kWanted : limit.rlim_max;
    if (target <= limit.rlim_cur) {
        std::cerr << "warning: the stack is limited to " << (limit.rlim_cur >> 20) << " MiB and cannot be raised to 64 MiB\n";
        return;
    }
    limit.rlim_cur = target;
    if (setrlimit(RLIMIT_STACK, &limit) != 0) return;
    setenv(marker.c_str(), "1", 1);
    // Through the resolved path: executing /proc/self/exe itself would rename
    // the process to "exe".
    const std::filesystem::path self = portablekit::executable_path();
    execv(self.empty() ? "/proc/self/exe" : self.c_str(), argv);
    // Still here: carry on with the stack there is.
    std::cerr << "warning: could not restart with a larger stack; deep call chains may overflow\n";
}
#endif

std::uint64_t configured_max_dispatches() {
    // No limit unless one is asked for: the old default (4 billion dispatches)
    // stopped the game after under an hour of play.
    // PSPRECOMP_MAX_DISPATCHES still bounds a test run.
    constexpr std::uint64_t default_limit = std::numeric_limits<std::uint64_t>::max();
    const char *text = std::getenv("PSPRECOMP_MAX_DISPATCHES");
    if (text == nullptr || *text == '\0') return default_limit;
    errno = 0;
    char *end = nullptr;
    const unsigned long long parsed = std::strtoull(text, &end, 0);
    if (errno == ERANGE || end == text || *end != '\0' || parsed == 0u)
        throw psprecomp::Error(std::string("Invalid PSPRECOMP_MAX_DISPATCHES value: ") + text);
    return static_cast<std::uint64_t>(parsed);
}

std::string usage() {
    const std::string app = portablekit::game().app_name;
    return "usage: " + app + " [game_dir]\n"
           "       " + app + " --install [image.iso [--in-place]]\n"
           "       " + app + " --adhoc-server [port]\n"
           "       " + app + " --import-soundtrack folder [--image image.iso] [--out folder]\n"
           "  game_dir        play from a directory holding EBOOT.ELF, disc.iso and ms0/\n"
           "  --install       run the setup again on screen, then play\n"
           "  --install image set up from image.iso without the setup screens, then exit\n"
           "  --in-place      use the image where it is instead of copying it\n"
           "  --import-soundtrack  build the game's music from your copy of its soundtrack\n"
           "                  (any audio files in folder), then exit\n"
           "  --adhoc-server  run only the ad hoc server that Network > Host a session\n"
           "                  starts, on TCP port (default 27312) and the next one up,\n"
           "                  announced on the local network, until Ctrl+C\n";
}

struct Options {
    std::optional<std::filesystem::path> game_dir;
    bool install = false;
    std::optional<std::filesystem::path> install_image;
    bool in_place = false;
};

class UsageError final : public std::runtime_error {
public:
    explicit UsageError(const std::string &message) : std::runtime_error(message) {}
};

Options parse_options(int argc, char **argv) {
    Options options;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") throw UsageError("");
        if (arg == "--install") options.install = true;
        else if (arg == "--in-place") options.in_place = true;
        else if (!arg.empty() && arg[0] == '-') throw UsageError("unknown option " + arg);
        else if (options.install && !options.install_image) options.install_image = portablekit::install::path_from_utf8(arg);
        else if (!options.install && !options.game_dir) options.game_dir = std::filesystem::path(arg);
        else throw UsageError("unexpected argument " + arg);
    }
    if (options.in_place && !options.install_image) throw UsageError("--in-place needs --install image.iso");
    if (options.install && options.game_dir) throw UsageError("--install does not take a game_dir");
    return options;
}

struct GameFiles {
    std::filesystem::path executable;
    std::filesystem::path disc_image; // empty: disc0: is unavailable
    std::filesystem::path memory_stick;
};

// The layout a game_dir has always had; the profile's game directory by default.
GameFiles files_in_game_directory(const std::filesystem::path &game_dir) {
    GameFiles files;
    files.executable = game_dir / "EBOOT.ELF";
    files.disc_image = game_dir / "disc.iso";
    files.memory_stick = portablekit::memory_stick_directory(game_dir);
    if (!std::filesystem::exists(files.disc_image)) {
        std::cerr << "warning: " << files.disc_image.string() << " not found; disc0: is unavailable\n";
        files.disc_image.clear();
    }
    return files;
}

bool has_game_data(const std::filesystem::path &game_dir) {
    std::error_code ec;
    return std::filesystem::exists(std::filesystem::symlink_status(game_dir / "EBOOT.ELF", ec)) ||
           std::filesystem::exists(std::filesystem::symlink_status(game_dir / "disc.iso", ec));
}

// the profile's game directory in the checkout this was built from, for developer
// builds; empty in a release build, which must not depend on the machine it
// was built on.
std::filesystem::path checkout_game_directory() {
#if defined(PORTABLEKIT_DEFAULT_GAME_DIR)
    return PORTABLEKIT_DEFAULT_GAME_DIR;
#else
    return {};
#endif
}

// ms0 of an installation lives in the per-user data directory with the rest
// of it. Saves a developer build made in the checkout before that stay in use
// until ms0 exists in the data directory.
std::filesystem::path installed_memory_stick(const std::filesystem::path &data_dir,
                                             const std::filesystem::path &checkout_game_dir) {
    const std::filesystem::path memory_stick = portablekit::memory_stick_directory(data_dir);
    std::error_code ec;
    if (!checkout_game_dir.empty() && !std::filesystem::exists(memory_stick, ec)) {
        const std::filesystem::path legacy = portablekit::memory_stick_directory(checkout_game_dir);
        if (std::filesystem::is_directory(legacy / "PSP" / "SAVEDATA", ec)) {
            std::cerr << "note: using the saves in " << legacy.string() << "; move that directory to "
                      << memory_stick.string() << " to keep them with the installation\n";
            return legacy;
        }
    }
    return memory_stick;
}

// The SHA-256 of an executable's code: every executable section and every
// relocation section, in file order (ProfileVariant::shared_code_sha256). Two
// executables with the same value differ only in data, so one corpus runs both.
std::string code_sha256(const psprecomp::Elf32Image &elf) {
    std::vector<std::uint8_t> code;
    const std::vector<std::uint8_t> &bytes = elf.bytes();
    for (const psprecomp::ElfSection &section : elf.sections()) {
        const bool executable = (section.flags & 0x4u) != 0u;  // SHF_EXECINSTR
        if (!executable && section.type != psprecomp::kSectionTypePspRel) continue;
        if (static_cast<std::uint64_t>(section.offset) + section.size > bytes.size()) return {};
        code.insert(code.end(), bytes.begin() + section.offset, bytes.begin() + section.offset + section.size);
    }
    return code.empty() ? std::string{} : psprecomp::sha256_bytes(code);
}

// A launcher or diagnostic route can isolate saves for one process.  It never
// changes the installed location and keeps a first-run trace from touching a
// player's real saves.
std::optional<std::filesystem::path> memory_stick_override() {
    if (const char *path = portablekit::env("MEMORY_STICK"); path != nullptr && *path != '\0')
        return portablekit::install::path_from_utf8(path);
    return std::nullopt;
}

// Finds the game: an explicit game_dir, then the per-user data directory the
// installer fills, then the profile's game directory in a developer build. With none of
// them, runs the installer. Empty when the player quit or nothing could be set up.
std::optional<GameFiles> locate_game(const Options &options) {
    namespace install = portablekit::install;
    if (options.game_dir) return files_in_game_directory(*options.game_dir);
    if (const char *dir = portablekit::env("GAME_DIR"); dir != nullptr && *dir != '\0')
        return files_in_game_directory(dir);

    // A launcher may select another verified edition without changing the
    // installed files or the player's save location.  Both overrides are
    // deliberately process-local: a disc image and its executable must be a
    // matched pair, rather than treating a translation as assets alone.
    std::filesystem::path disc_override;
    if (const char *image = portablekit::env("DISC_IMAGE"); image != nullptr && *image != '\0')
        disc_override = install::path_from_utf8(image);
    std::filesystem::path executable_override;
    if (const char *executable = portablekit::env("EXECUTABLE"); executable != nullptr && *executable != '\0')
        executable_override = install::path_from_utf8(executable);

    const std::filesystem::path checkout_game_dir = checkout_game_directory();
    const std::filesystem::path data_dir = install::user_data_directory();
    bool run_setup = options.install;
    for (;;) {
        if (!run_setup) {
            if (const auto installed = install::find_installation(data_dir)) {
                std::error_code ec;
                const std::filesystem::path &disc_image =
                    disc_override.empty() ? installed->disc_image : disc_override;
                const std::filesystem::path &executable =
                    executable_override.empty() ? installed->executable : executable_override;
                if (std::filesystem::is_regular_file(disc_image, ec) && std::filesystem::is_regular_file(executable, ec)) {
                    GameFiles files;
                    files.executable = executable;
                    files.disc_image = disc_image;
                    files.memory_stick = memory_stick_override().value_or(installed_memory_stick(data_dir, checkout_game_dir));
                    if (!disc_override.empty())
                        std::cout << "note: using launcher disc-image override: " << disc_image.string() << "\n";
                    if (!executable_override.empty())
                        std::cout << "note: using launcher executable override: " << executable.string() << "\n";
                    if (memory_stick_override())
                        std::cout << "note: using launcher memory-stick override: " << files.memory_stick.string() << "\n";
                    return files;
                }
                const std::string where = install::path_to_utf8(disc_image);
                const std::string project = portablekit::game().project_name;
                const std::string app = portablekit::game().app_name;
                const std::string message =
                    installed->image_copied
                        ? "The copy of the disc image " + project + " made is missing:\n" + where +
                              "\n\nSet up again to restore it (" + app + " --install)."
                        : "The disc image " + project + " was set up with is no longer at:\n" + where +
                              "\n\nPut it back there, or set up again to choose where it is now "
                              "(" + app + " --install).";
                if (!install::report_problem("Disc image not found", message, true)) return std::nullopt;
                run_setup = true;
                continue;
            }
            if (!checkout_game_dir.empty() && has_game_data(checkout_game_dir))
                return files_in_game_directory(checkout_game_dir);
        }

        auto ui = install::make_installer_ui();
        if (!ui) {
            std::cerr << "No game data found in " << install::path_to_utf8(data_dir)
                      << (checkout_game_dir.empty() ? std::string() : " or " + checkout_game_dir.string()) << ".\n"
                      << "Set up from your disc image of " << portablekit::game().game_title << " (" << portablekit::game().disc_id_display
                      << ") with:\n  " << portablekit::game().app_name << " --install /path/to/image.iso\n";
            return std::nullopt;
        }
        if (!install::run_installer(*ui, data_dir)) return std::nullopt;
        run_setup = false;
    }
}

int install_from_command_line(const Options &options) {
    namespace install = portablekit::install;
    const std::filesystem::path data_dir = install::user_data_directory();
    try {
        install::install(*options.install_image,
                         options.in_place ? install::ImageStorage::InPlace : install::ImageStorage::Copy, data_dir,
                         install::print_progress);
    } catch (const install::InstallError &e) {
        std::cerr << "Setup failed: " << e.what() << "\n";
        return 1;
    }
    std::cout << "Game data is ready in " << install::path_to_utf8(data_dir) << ". Start " << portablekit::game().app_name << " to play.\n";
    return 0;
}

std::atomic<bool> stop_server{false};

extern "C" void on_stop_signal(int) { stop_server = true; }

// The built-in ad hoc server without the game, for leaving it running.
int run_adhoc_server(int argc, char **argv) {
    using namespace portablekit::adhoc;
    ServerConfig config;
    config.print_events = true;
    if (argc > 2) {
        const unsigned long port = std::strtoul(argv[2], nullptr, 10);
        if (port < 1024u || port > 65534u) {
            std::cerr << portablekit::game().app_name << ": --adhoc-server takes a port from 1024 to 65534\n";
            return 2;
        }
        config.adhocctl_port = static_cast<std::uint16_t>(port);
    }
    Server server;
    if (!server.start(config)) {
        std::cerr << "Cannot start the ad hoc server: " << server.status().error << "\n";
        return 1;
    }
    std::string name = local_host_name();
    if (name.empty()) name = std::string(portablekit::game().project_name) + " server";
    Discovery::get().start_announcing(config.adhocctl_port, [&server, name] {
        Announcement info;
        info.name = name;
        const ServerStatus status = server.status();
        info.players = static_cast<unsigned>(status.players.size());
        info.product = status.players.empty() ? portablekit::active_adhoc_product_code()
                                             : status.players.front().product.c_str();
        return info;
    });
    const std::string suffix =
        config.adhocctl_port == kAdhocctlPort ? std::string() : ":" + std::to_string(config.adhocctl_port);
    std::cout << "Ad hoc server on TCP " << config.adhocctl_port << " and " << relay_port_for(config.adhocctl_port)
              << ", announced on the local network as \"" << name << "\".\nPlayers join with one of:\n";
    for (const LocalAddress &address : local_addresses())
        std::cout << "  " << address.address << suffix << "   (" << address.network << ", " << address.interface
                  << ")\n";
    std::cout << "Ctrl+C stops it." << std::endl;
    std::signal(SIGINT, on_stop_signal);
    std::signal(SIGTERM, on_stop_signal);
    while (!stop_server) std::this_thread::sleep_for(std::chrono::milliseconds(200));
    Discovery::get().shutdown();
    server.stop();
    Client::get().shutdown();
    return 0;
}

} // namespace

// --import-soundtrack <folder> [--image <image.iso>] [--out <folder>]: builds the
// game's music from the player's soundtrack files (audio/soundtrack_import_run.hpp).
int run_soundtrack_import(int argc, char **argv) {
    namespace install = portablekit::install;
    const portablekit::GameProfile &game = portablekit::game();
    if (game.soundtrack_music == nullptr || game.soundtrack_table == nullptr) {
        std::cerr << game.app_name << " has no soundtrack import\n";
        return 2;
    }
    std::optional<std::filesystem::path> folder, image, out;
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if ((arg == "--image" || arg == "--out") && i + 1 < argc) {
            (arg == "--image" ? image : out) = install::path_from_utf8(argv[++i]);
        } else if (!arg.empty() && arg[0] != '-' && !folder) {
            folder = install::path_from_utf8(arg);
        } else {
            std::cerr << game.app_name << ": --import-soundtrack folder [--image image.iso] [--out folder]\n";
            return 2;
        }
    }
    if (!folder) {
        std::cerr << game.app_name << ": --import-soundtrack needs the folder holding the soundtrack's files\n";
        return 2;
    }
    // The disc image: --image, else the game folder's disc.iso, else the
    // installation's; only one that exists counts. A game whose music can't be
    // read (VC3) builds from the album alone and is given an empty path.
    std::error_code ec;
    const auto exists = [&ec](const std::filesystem::path &path) {
        return !path.empty() && std::filesystem::is_regular_file(path, ec);
    };
    if (!image) {
        for (const char *name : {"GAME_DIR", "DATA_DIR"})
            if (const char *dir = portablekit::env(name); !image && dir != nullptr && *dir != '\0')
                if (exists(install::path_from_utf8(dir) / "disc.iso")) image = install::path_from_utf8(dir) / "disc.iso";
        if (!image)
            if (const auto installed = install::find_installation(install::user_data_directory()))
                if (exists(installed->disc_image)) image = installed->disc_image;
        if (!image && !checkout_game_directory().empty() && exists(checkout_game_directory() / "disc.iso"))
            image = checkout_game_directory() / "disc.iso";
    } else if (!exists(*image)) {
        std::cerr << "No disc image at " << install::path_to_utf8(*image) << "\n";
        return 1;
    }
    std::vector<portablekit::audio::soundtrack::GameTrack> tracks;
    std::string error;
    if (image) std::cout << "Reading the game's music from " << install::path_to_utf8(*image) << std::endl;
    if (!game.soundtrack_music(image ? *image : std::filesystem::path{}, tracks, error)) {
        if (!image) std::cerr << "No disc image found: set the game up first, or give --image image.iso\n";
        else std::cerr << "Can't read the game's music: " << error << "\n";
        return 1;
    }
    const std::filesystem::path target = out ? *out : portablekit::audio::soundtrack::default_soundtrack_folder();
    std::cout << tracks.size() << " music tracks; writing to " << install::path_to_utf8(target) << std::endl;
    return portablekit::audio::soundtrack::run_import(*folder, target, tracks, game.soundtrack_table());
}

// A program that wraps the port (the desktop app in apps/portablekit) compiles
// this file with PORTABLEKIT_HOST_MAIN_NAME set, so it can choose the game and
// prepare its files before this runs it.
#if defined(PORTABLEKIT_ANDROID_APP)
// android_app.cpp owns the entry point SDL calls and runs this on a thread
// with the stack the game needs; restarting the process to get one is not an
// option inside an app.
int portablekit_main(int argc, char **argv) {
#elif defined(PORTABLEKIT_HOST_MAIN_NAME)
int PORTABLEKIT_HOST_MAIN_NAME(int argc, char **argv) {
#else
int main(int argc, char **argv) {
#endif
#if defined(__linux__) && !defined(PORTABLEKIT_ANDROID_APP)
    ensure_main_stack(argv);
#endif
    try {
        if (argc > 1 && std::string(argv[1]) == "--adhoc-server") return run_adhoc_server(argc, argv);
        if (argc > 1 && std::string(argv[1]) == "--import-soundtrack") return run_soundtrack_import(argc, argv);
        Options options;
        try {
            options = parse_options(argc, argv);
        } catch (const UsageError &e) {
            if (*e.what() == '\0') {
                std::cout << usage();
                return 0;
            }
            std::cerr << portablekit::game().app_name << ": " << e.what() << "\n" << usage();
            return 2;
        }
        if (options.install_image) return install_from_command_line(options);
#if defined(PORTABLEKIT_ANDROID_APP)
        {
            // "Set up game data again" from the menu, left for this start.
            std::error_code ec;
            const std::filesystem::path marker =
                portablekit::install::user_data_directory() / portablekit::install::kSetupMarkerFile;
            if (std::filesystem::remove(marker, ec)) options.install = true;
        }
#endif

        const std::optional<GameFiles> files = locate_game(options);
        if (!files) return 1;
        const std::filesystem::path &executable = files->executable;
        portablekit::ProfilePaths paths;
        paths.disc_image = files->disc_image;
        paths.memory_stick = files->memory_stick;
        if (!std::filesystem::is_regular_file(executable))
            throw psprecomp::Error("Missing " + executable.string() + " (run scripts/prepare_game.sh)");

        const std::string sha256 = psprecomp::sha256_file(executable);
        // Which edition this is decides which corpus may run it: code
        // generated from another executable must never run this one.
        const portablekit::ProfileVariant *variant = portablekit::find_variant(sha256);
        const bool known_executable = portablekit::is_known_executable(sha256);
        portablekit::set_active_variant(variant);
        if (!known_executable)
            std::cerr << "warning: " << executable.string() << " (SHA-256 " << sha256
                      << ") is not an executable this build knows; it runs under the interpreter, without "
                         "recompiled code\n";
        else if (variant != nullptr)
            std::cout << "Edition:    " << variant->name << "\n";

        const psprecomp::Elf32Image elf = psprecomp::Elf32Image::from_file(executable);
        const std::uint32_t load_base = portablekit::game().load_base;
        const std::uint32_t ram_bytes = portablekit::game().guest_ram_bytes;
        if (elf.required_ram_size(load_base) > ram_bytes)
            throw psprecomp::Error("The executable needs more than the " + std::to_string(ram_bytes >> 20) +
                                   " MiB of guest memory this profile declares");

        psprecomp::Runtime runtime(ram_bytes);
        for (const EmbeddedNid &entry : kEmbeddedNids) runtime.nids().add(entry.library, entry.nid, entry.name);
        (void)elf.load_and_relocate(runtime.memory(), load_base);
        if (known_executable && variant == nullptr) {
            psprecomp::register_generated_functions(runtime);
        } else if (variant != nullptr && variant->shared_code_sha256 != nullptr) {
            // An edition with the profile's own code (only its data differs):
            // the main corpus runs it once the code is checked byte for byte.
            const std::string code = code_sha256(elf);
            if (code == variant->shared_code_sha256) {
                psprecomp::register_generated_functions(runtime);
                std::cout << "Code:       the same as " << portablekit::game().release_name
                          << " (checked); its recompiled code runs this edition\n";
            } else {
                std::cerr << "warning: " << variant->name << " has code SHA-256 " << code << ", not "
                          << variant->shared_code_sha256 << "; it runs under the interpreter\n";
            }
        } else if (variant != nullptr) {
            // An edition's corpus is a library of its own (generated-variants/<key>/).
            const std::filesystem::path library = portablekit::variant_corpus_path(*variant);
            std::string error;
            if (!std::filesystem::exists(library))
                std::cout << "No recompiled code for " << variant->name << " (" << library.string()
                          << "); it runs under the interpreter.\n";
            else if (const auto corpus = portablekit::open_corpus_library(library, sha256, error))
                corpus->register_all(runtime);
            else
                std::cerr << "warning: cannot use " << library.string() << ": " << error << "\n";
        }
        portablekit::install_system(runtime, elf, paths);

        std::cout << portablekit::game().app_name << " PSP bootstrap\n"
                  << "Executable: " << executable.string() << "\n"
                  << "SHA-256:    " << sha256 << "\n"
                  << "Disc image: " << (paths.disc_image.empty() ? "<none>" : paths.disc_image.string()) << "\n"
                  << "Entry:      " << psprecomp::hex32(elf.runtime_entry(load_base)) << "\n"
                  << "Functions:  " << runtime.function_count() << "\n";
        if (runtime.function_count() == 0u) {
            if (!psprecomp::interpreter_fallback_enabled()) {
                std::cout << "No recompiled code is linked, and the interpreter is off "
                             "(PSPRECOMP_NO_INTERPRETER). Generate the corpus and rebuild.\n";
                return 3;
            }
            // Bringing a new game up: the interpreter runs it while its code is
            // still being recompiled, which is how the system calls, graphics
            // features and instructions it needs are found without waiting
            // hours for the corpus. It is roughly twenty times slower.
            std::cout << "No recompiled code is linked; running under the interpreter.\n";
        }

        runtime.run(elf.runtime_entry(load_base), configured_max_dispatches());
        std::cout << "Runtime stopped: " << runtime.stop_reason() << "\n";
        // Quit from the menu, a closed window or the game ending: the network
        // threads stop here, while everything they use still exists.
        portablekit::adhoc_shutdown();
        // "Set up game data again" in the in-game menu.
        if (portablekit::install::setup_requested_on_exit()) return portablekit::install::restart_for_setup(argv[0]);
        // "Restart now" after importing a save.
        if (portablekit::install::restart_requested_on_exit()) return portablekit::install::restart(argv);
        std::cout << portablekit::kernel().describe_threads() << "\n";
        runtime.report_hle_histogram();
        portablekit::gpu::GeState::report_ignored_commands();
        // The player closing the window or quitting from the menu is a normal end,
        // not a failure (launchers showed "closed with code 4": GitHub issue #7,
        // 2026-12-06); 4 stays for a runtime stopped by anything else.
        const std::string &stopped = runtime.stop_reason();
        if (stopped.empty() || stopped == "window closed" || stopped == "quit from the menu") return 0;
        return 4;
    } catch (const std::exception &e) {
        portablekit::adhoc_shutdown();
        std::cerr << portablekit::game().app_name << " error: " << e.what() << "\n";
        return 1;
    }
}
