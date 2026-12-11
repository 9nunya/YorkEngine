// A headless server and N windowed clients (hidden windows, the player's own
// engine config) in one process, joined over localhost UDP. Guards the real
// startup path: a client that hashes a different game id than the server is
// refused with "version mismatch" even though every lower-level test passes.
// Usage: NetJoinTest <clients>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "engine/core/engine.hxx"
#include "engine/project/project.hxx"
#include "engine/ui/shell_service.hxx"

namespace {
    void check(const bool ok, const std::string &what) { if (!ok) throw std::runtime_error(what); }
}

int main(const int argc, char **argv) {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / ("york_net_join_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    try {
        using namespace york::engine;
        const int clients = argc > 1 ? std::stoi(argv[1]) : 1;
        check(clients >= 1 && clients <= 16, "client count out of range");
        const bool real = argc > 2;   // NetJoinTest <clients> <project.yorkproj>: run a real game instead of the stub
        const auto project = real ? ProjectManager::open(argv[2]) : ProjectManager::create(dir, "NetJoinGame");
        if (!real) {
            std::ofstream main{project.resolve("src/main.luau")};
            main << "local Net = game.Net\n"
                    "Net.PlayerAdded:Connect(function(p) print('joined', p.Name) end)\n"
                    "print('role', Net.GetRole())\n"
                    // The role must already be known while the entry script runs (games branch on it right here).
                    "if Net.GetRole() == 'Standalone' then error('the role was not known to the entry script') end\n"
                    "if Net.IsServer() and Net.IsClient() then error('a dedicated server reported being a client') end\n"
                    // Parts that move every frame: the server streams creates (reliable) and
                    // positions (unreliable) at once, so updates race their own creates.
                    "if Net.IsServer() then\n"
                    "  local parts = {}\n"
                    "  for i = 1, 1500 do\n"
                    "    local p = Instance.new('Part'); p.Name = 'Mover' .. i; p.Parent = game.World; parts[i] = p\n"
                    "  end\n"
                    "  local t = 0\n"
                    "  game:GetService('RunService').Heartbeat:Connect(function(dt)\n"
                    "    t += dt\n"
                    "    for i, p in parts do p.Position = vector.create(i, math.sin(t * 3 + i) * 4, t) end\n"
                    "  end)\n"
                    "end\n";
        }
        const std::uint16_t port = static_cast<std::uint16_t>(48000 + (std::chrono::steady_clock::now().time_since_epoch().count() % 2000));
        const auto base = [&](EngineConfig config) {
            config.windowTitle = project.name;
            config.moduleRoot = project.resolve("src");
            config.fileSystemRoot = project.manifest.parent_path();
            config.netPort = port;
            config.scriptExecutionBudget = std::chrono::seconds{10};
            return config;
        };

        Engine server{base({.headless = true, .netRole = NetworkService::Role::Server, .maxPlayers = 16})};
        server.initialize();
        { const auto why = server.startProject(project); check(why.empty(), "server failed to start: " + why); }

        struct Client { std::unique_ptr<Engine> engine; std::string refused, failure; bool dropped = false; };
        std::vector<Client> joined;
        for (int i = 0; i < clients; ++i) {
            Client c;
            c.engine = std::make_unique<Engine>(base({.windowVisible = false, .netRole = NetworkService::Role::Client,
                                                      .netServer = "127.0.0.1:" + std::to_string(port),
                                                      .playerName = "Tester" + std::to_string(i), .shellUi = true}));
            c.engine->initialize();
            joined.push_back(std::move(c));
        }
        for (auto &c : joined) {
            Client *self = &c;
            c.engine->network()->ConnectFailed.connect([self](std::string why) { self->refused = std::move(why); });
            c.engine->network()->Failure.connect([self](std::string why) { self->failure = std::move(why); });
            c.engine->network()->Disconnected.connect([self](std::string, bool) { self->dropped = true; });
            const auto diagnostic = c.engine->startProject(project);
            check(diagnostic.empty(), "client failed to start: " + diagnostic);
        }

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
        const auto allIn = [&] {
            if (server.network()->players().size() != static_cast<std::size_t>(clients)) return false;
            for (auto &c : joined) if (c.engine->network()->localPlayer() == 0) return false;
            return true;
        };
        while (!allIn() && std::chrono::steady_clock::now() < deadline) {
            server.step(1.0f / 60.0f);
            for (auto &c : joined) c.engine->step(1.0f / 60.0f);
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        for (std::size_t i = 0; i < joined.size(); ++i)
            check(joined[i].refused.empty(), "client " + std::to_string(i) + " was refused: " + joined[i].refused);
        check(server.network()->players().size() == static_cast<std::size_t>(clients),
              "server sees " + std::to_string(server.network()->players().size()) + " players, expected " + std::to_string(clients));
        for (std::size_t i = 0; i < joined.size(); ++i)
            check(joined[i].engine->network()->localPlayer() != 0, "client " + std::to_string(i) + " never got a player id");

        // Stay connected: nobody is dropped by a strike or a timeout over a second of traffic.
        for (int i = 0; i < 60; ++i) {
            server.step(1.0f / 60.0f);
            for (auto &c : joined) c.engine->step(1.0f / 60.0f);
            std::this_thread::sleep_for(std::chrono::milliseconds{16});
        }
        for (std::size_t i = 0; i < joined.size(); ++i) check(joined[i].failure.empty(), "client " + std::to_string(i) + " rejected the server's data: " + joined[i].failure);
        for (std::size_t i = 0; i < joined.size(); ++i) check(!joined[i].dropped, "client " + std::to_string(i) + " was disconnected");
        check(server.network()->players().size() == static_cast<std::size_t>(clients), "a player was lost");

        std::cout << "1 host, " << clients << " client(s) ok\n";
        fs::remove_all(dir);
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "FAILED: " << error.what() << '\n';
        std::error_code ignore;
        fs::remove_all(dir, ignore);
        return 1;
    }
}
