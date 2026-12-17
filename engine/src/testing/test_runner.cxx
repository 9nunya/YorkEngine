#include "engine/testing/test_runner.hxx"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <variant>

#include <glm/glm.hpp>

#include "engine/core/engine.hxx"
#include "engine/net/network_service.hxx"
#include "engine/physics/simulation.hxx"
#include "engine/project/project.hxx"
#include "engine/render/graphics_service.hxx"
#include "engine/scripting/luau_runtime.hxx"
#include "engine/scripting/run_context.hxx"
#include "lua.h"
#include "lualib.h"
#include "platform/window.hxx"
#include "util/logger.hxx"

namespace york::engine::testing::detail {
    // engine/testing/york_test.luau, embedded at configure time.
    extern const unsigned char kYorkTestModule[];
    extern const std::size_t kYorkTestModuleSize;
}

namespace york::engine::testing {
    std::optional<Speed> parseSpeed(const std::string_view name) noexcept {
        if (name == "asap") return Speed::Asap;
        if (name == "realtime") return Speed::Realtime;
        return std::nullopt;
    }

    std::string_view speedName(const Speed speed) noexcept {
        return speed == Speed::Realtime ? "realtime" : "asap";
    }

    std::string_view testModuleSource() noexcept {
        return {reinterpret_cast<const char *>(detail::kYorkTestModule), detail::kYorkTestModuleSize};
    }

    namespace {
        namespace fs = std::filesystem;
        using Clock = std::chrono::steady_clock;

        constexpr double kFrameSeconds = 1.0 / 60.0;
        constexpr int kMaxClients = 16;

        // ---- what a test file declares --------------------------------------

        struct TestOptions {
            std::string scenario{"standalone"};
            int clients{1};
            std::optional<Speed> speed;
            double timeout{30.0};
            std::string setup{"project"};
            unsigned workers{1};
        };

        struct DiscoveredTest {
            std::string fileName;   // "tests/x.test.luau"
            fs::path file;
            std::string id;         // "describe > name"
            std::string fullName;   // "tests/x.test.luau > describe > name"
            TestOptions options;
            bool skipped{false};
            std::string loadError;  // set: the file itself failed to load
        };

        enum class Outcome { Pass, Fail, Skip };

        struct TestResult {
            const DiscoveredTest *test{};
            Outcome outcome{Outcome::Pass};
            std::string message;
            std::string where;      // the scenario's participants, for the report
            double simulatedSeconds{};
            double wallSeconds{};
            std::vector<std::string> output;
        };

        // ---- one test run: the participants and what they share -------------

        using SharedValue = std::variant<std::monostate, bool, double, std::string, glm::vec3>;

        struct Session;

        struct Participant {
            std::string role;       // "standalone" | "server" | "client"
            int index{};            // client number, 1-based; 0 otherwise
            std::string label;      // "server", "client 2", ...
            Session *session{};
            std::unique_ptr<Engine> engine;
            bool finished{false};
            std::string status;     // "pass" | "fail" | "skip" | "idle"
            std::string message;
            std::vector<std::string> output;
            std::vector<std::string> errors;
            std::map<std::string, int, std::less<>> arrivals;
        };

        struct Session {
            bool discovering{false};
            std::string selected;
            std::string scenario;
            int clients{0};
            double time{0.0};       // simulated seconds since the engines booted
            double testStart{0.0};  // `time` when the test bodies started
            double clockBase{0.0};  // wall seconds at boot: the network clock's origin
            std::optional<Speed> speedRequest;
            std::map<std::string, SharedValue, std::less<>> shared;
            std::vector<std::unique_ptr<Participant>> participants;
            // Discovery only.
            std::vector<DiscoveredTest> *discovered{};
            const DiscoveredTest *fileTemplate{};
        };

        // ---- the york/testhost native module ---------------------------------

        Participant &participantFrom(lua_State *state) {
            return *static_cast<Participant *>(lua_touserdata(state, lua_upvalueindex(1)));
        }

        std::string readOptions(lua_State *state, const int index, TestOptions &options) {
            lua_pushnil(state);
            while (lua_next(state, index) != 0) {
                if (lua_type(state, -2) != LUA_TSTRING) {
                    lua_pop(state, 2);
                    return "option names must be strings";
                }
                const std::string key = lua_tostring(state, -2);
                const int type = lua_type(state, -1);
                std::string error;
                const auto text = [&]() -> std::string {
                    if (type != LUA_TSTRING) error = "'" + key + "' must be a string";
                    return type == LUA_TSTRING ? lua_tostring(state, -1) : "";
                };
                const auto number = [&]() -> double {
                    if (type != LUA_TNUMBER) error = "'" + key + "' must be a number";
                    return type == LUA_TNUMBER ? lua_tonumber(state, -1) : 0.0;
                };
                if (key == "scenario") {
                    options.scenario = text();
                    if (error.empty() && options.scenario != "standalone" && options.scenario != "server" &&
                        options.scenario != "client" && options.scenario != "network")
                        error = "scenario must be \"standalone\", \"server\", \"client\" or \"network\", not \"" +
                                options.scenario + "\"";
                } else if (key == "clients") {
                    const double value = number();
                    if (error.empty() && (value != std::floor(value) || value < 1 || value > kMaxClients))
                        error = "clients must be a whole number from 1 to " + std::to_string(kMaxClients);
                    options.clients = static_cast<int>(value);
                } else if (key == "speed") {
                    const std::string value = text();
                    if (error.empty()) {
                        options.speed = parseSpeed(value);
                        if (!options.speed) error = "speed must be \"asap\" or \"realtime\", not \"" + value + "\"";
                    }
                } else if (key == "timeout") {
                    options.timeout = number();
                    if (error.empty() && !(options.timeout > 0.0)) error = "timeout must be a positive number of seconds";
                } else if (key == "setup") {
                    options.setup = text();
                    if (error.empty() && options.setup != "project" && options.setup != "scene" && options.setup != "empty")
                        error = "setup must be \"project\", \"scene\" or \"empty\", not \"" + options.setup + "\"";
                } else if (key == "workers") {
                    const double value = number();
                    if (error.empty() && (value != std::floor(value) || value < 1 || value > 16))
                        error = "workers must be a whole number from 1 to 16";
                    options.workers = static_cast<unsigned>(value);
                } else {
                    error = "unknown option '" + key +
                            "' (expected scenario, clients, speed, timeout, setup or workers)";
                }
                lua_pop(state, 1);
                if (!error.empty()) {
                    lua_pop(state, 1);
                    return error;
                }
            }
            if (options.clients != 1 && options.scenario != "network")
                return "clients is only meaningful with scenario = \"network\"";
            return {};
        }

        int hostRegister(lua_State *state) {
            Participant &self = participantFrom(state);
            const char *id = luaL_checkstring(state, 1);
            luaL_checktype(state, 2, LUA_TTABLE);
            const bool skipped = lua_toboolean(state, 3) != 0;
            Session &session = *self.session;
            if (!session.discovering)
                return 0;
            DiscoveredTest test = *session.fileTemplate;
            test.id = id;
            test.fullName = test.fileName + " > " + test.id;
            test.skipped = skipped;
            // A bad option comes back as a message: york/test raises it at
            // the test's own line in the test file.
            if (const std::string error = readOptions(state, 2, test.options); !error.empty()) {
                const std::string message = "test \"" + std::string{id} + "\": " + error;
                lua_pushlstring(state, message.data(), message.size());
                return 1;
            }
            session.discovered->push_back(std::move(test));
            return 0;
        }

        int pushText(lua_State *state, const std::string_view text) {
            lua_pushlstring(state, text.data(), text.size());
            return 1;
        }

        int hostSelected(lua_State *state) { return pushText(state, participantFrom(state).session->selected); }
        int hostRole(lua_State *state) { return pushText(state, participantFrom(state).role); }
        int hostScenario(lua_State *state) { return pushText(state, participantFrom(state).session->scenario); }

        int hostIndex(lua_State *state) {
            lua_pushinteger(state, participantFrom(state).index);
            return 1;
        }

        int hostClients(lua_State *state) {
            lua_pushinteger(state, participantFrom(state).session->clients);
            return 1;
        }

        int hostTime(lua_State *state) {
            const Session &session = *participantFrom(state).session;
            lua_pushnumber(state, session.time - session.testStart);
            return 1;
        }

        int hostArrive(lua_State *state) {
            Participant &self = participantFrom(state);
            const int round = ++self.arrivals[luaL_checkstring(state, 1)];
            lua_pushinteger(state, round);
            return 1;
        }

        int arrivalsAt(const Participant &participant, const std::string_view name) {
            const auto found = participant.arrivals.find(name);
            return found == participant.arrivals.end() ? 0 : found->second;
        }

        // A barrier round is released once every participant still running
        // the test has arrived that many times; finished ones don't hold it.
        int hostReleased(lua_State *state) {
            const Session &session = *participantFrom(state).session;
            const std::string_view name = luaL_checkstring(state, 1);
            const int round = luaL_checkinteger(state, 2);
            bool released = true;
            for (const auto &participant : session.participants)
                if (!participant->finished && arrivalsAt(*participant, name) < round)
                    released = false;
            lua_pushboolean(state, released ? 1 : 0);
            return 1;
        }

        int hostMissing(lua_State *state) {
            const Session &session = *participantFrom(state).session;
            const std::string_view name = luaL_checkstring(state, 1);
            const int round = luaL_checkinteger(state, 2);
            std::string missing;
            for (const auto &participant : session.participants)
                if (!participant->finished && arrivalsAt(*participant, name) < round)
                    missing += (missing.empty() ? "" : ", ") + participant->label;
            return pushText(state, missing.empty() ? "nobody" : missing);
        }

        int hostSet(lua_State *state) {
            Session &session = *participantFrom(state).session;
            const std::string key = luaL_checkstring(state, 1);
            switch (lua_type(state, 2)) {
                case LUA_TNONE:
                case LUA_TNIL: session.shared.erase(key); break;
                case LUA_TBOOLEAN: session.shared[key] = lua_toboolean(state, 2) != 0; break;
                case LUA_TNUMBER: session.shared[key] = lua_tonumber(state, 2); break;
                case LUA_TSTRING: session.shared[key] = std::string{lua_tostring(state, 2)}; break;
                case LUA_TVECTOR: {
                    const float *v = lua_tovector(state, 2);
                    session.shared[key] = glm::vec3{v[0], v[1], v[2]};
                    break;
                }
                default:
                    luaL_error(state, "t:set can share nil, booleans, numbers, strings and vectors, not a %s",
                               luaL_typename(state, 2));
            }
            return 0;
        }

        int hostGet(lua_State *state) {
            const Session &session = *participantFrom(state).session;
            const auto found = session.shared.find(std::string_view{luaL_checkstring(state, 1)});
            if (found == session.shared.end()) {
                lua_pushnil(state);
                return 1;
            }
            std::visit([state](const auto &value) {
                using T = std::decay_t<decltype(value)>;
                if constexpr (std::is_same_v<T, std::monostate>) lua_pushnil(state);
                else if constexpr (std::is_same_v<T, bool>) lua_pushboolean(state, value ? 1 : 0);
                else if constexpr (std::is_same_v<T, double>) lua_pushnumber(state, value);
                else if constexpr (std::is_same_v<T, std::string>) lua_pushlstring(state, value.data(), value.size());
                else lua_pushvector(state, value.x, value.y, value.z);
            }, found->second);
            return 1;
        }

        int hostSetSpeed(lua_State *state) {
            Session &session = *participantFrom(state).session;
            const char *name = luaL_checkstring(state, 1);
            const auto speed = parseSpeed(name);
            if (!speed)
                luaL_error(state, "speed must be \"asap\" or \"realtime\", not \"%s\"", name);
            session.speedRequest = speed;
            return 0;
        }

        int hostFinish(lua_State *state) {
            Participant &self = participantFrom(state);
            if (self.finished)
                return 0;
            self.finished = true;
            self.status = luaL_checkstring(state, 1);
            if (lua_isstring(state, 2))
                self.message = lua_tostring(state, 2);
            return 0;
        }

        void pushHostModule(lua_State *state, Participant &participant) {
            lua_newtable(state);
            const auto method = [&](const char *name, const lua_CFunction function) {
                lua_pushlightuserdata(state, &participant);
                lua_pushcclosure(state, function, name, 1);
                lua_setfield(state, -2, name);
            };
            method("register", hostRegister);
            method("selected", hostSelected);
            method("role", hostRole);
            method("index", hostIndex);
            method("clients", hostClients);
            method("scenario", hostScenario);
            method("time", hostTime);
            method("arrive", hostArrive);
            method("released", hostReleased);
            method("missing", hostMissing);
            method("set", hostSet);
            method("get", hostGet);
            method("setSpeed", hostSetSpeed);
            method("finish", hostFinish);
            lua_setreadonly(state, -1, true);
        }

        // ---- engines ---------------------------------------------------------

        std::string formatSeconds(const double value) {
            std::ostringstream text;
            text << value;
            return text.str();
        }

        double wallSeconds() {
            return std::chrono::duration<double>(Clock::now().time_since_epoch()).count();
        }

        std::string slug(const std::string_view text, const bool hashed = true) {
            std::string result;
            for (const unsigned char c : text) {
                if (std::isalnum(c)) result.push_back(static_cast<char>(std::tolower(c)));
                else if (!result.empty() && result.back() != '_') result.push_back('_');
            }
            while (!result.empty() && result.back() == '_') result.pop_back();
            if (result.size() > 64) result.resize(64);
            if (!hashed) return result.empty() ? "participant" : result;
            // A short hash keeps two long names that share a prefix apart.
            std::uint32_t hash = 2166136261u;
            for (const unsigned char c : text) hash = (hash ^ c) * 16777619u;
            std::ostringstream suffix;
            suffix << std::hex << std::setw(6) << std::setfill('0') << (hash & 0xffffffu);
            return (result.empty() ? "test" : result) + "-" + suffix.str();
        }

        struct EngineSetup {
            const Project &project;
            const RunnerOptions &options;
            std::ostream &out;
            fs::path captureRoot;   // empty: captures cannot be saved
            unsigned workers{1};
        };

        void makeEngine(Participant &participant, EngineConfig config, const EngineSetup &setup) {
            // The window title doubles as the network's game id (a server
            // refuses clients of another game), so it is the same everywhere.
            config.windowTitle = setup.project.name;
            config.windowWidth = 1280;
            config.windowHeight = 720;
            config.moduleRoot = setup.project.resolve("src");
            config.fileSystemRoot = setup.project.manifest.parent_path();
            config.windowVisible = setup.options.show && !config.headless;
            config.offscreen = !setup.options.show && !config.headless;
            config.scriptExecutionBudget = std::chrono::seconds{30};
            participant.engine = std::make_unique<Engine>(std::move(config));
            Engine &engine = *participant.engine;
            Session &session = *participant.session;
            engine.setClock([&session] { return session.clockBase + session.time; });
            const bool verbose = setup.options.verbose;
            std::ostream &out = setup.out;
            engine.setPrintHandler([&participant, verbose, &out](const std::string_view line) {
                participant.output.emplace_back(line);
                if (verbose) out << "    [" << participant.label << "] " << line << '\n';
            });
            engine.setLeveledDiagnosticHandler([&participant, verbose, &out](const std::string_view message,
                                                                             const LogLevel level) {
                const bool error = level == LogLevel::Error;
                participant.output.push_back(std::string{error ? "error: " : "warning: "} + std::string{message});
                if (error) participant.errors.emplace_back(message);
                if (verbose) out << "    [" << participant.label << "] " << participant.output.back() << '\n';
            });
            engine.scripting().addBuiltinModule("york/test", std::string{testModuleSource()});
            engine.scripting().addNativeModule("york/testhost",
                                               [&participant](lua_State *state) { pushHostModule(state, participant); });
            engine.initialize();
            // Physics: no wall-clock budget (a slow frame must not drop
            // simulated time) and, by default, the deterministic one-worker path.
            physics::SimulationSettings physics = engine.simulation().settings();
            physics.workerCount = setup.workers;
            physics.frameBudgetSeconds = 0.0f;
            engine.simulation().setSettings(physics);
            if (auto *graphics = engine.getService<GraphicsService>())
                graphics->setCaptureDirectory(setup.captureRoot.empty() ? fs::path{}
                                              : setup.captureRoot / slug(participant.label, false));
        }

        std::string readFile(const fs::path &file) {
            std::ifstream stream{file, std::ios::binary};
            if (!stream) throw std::runtime_error("cannot read " + file.string());
            return {std::istreambuf_iterator<char>{stream}, {}};
        }

        // ---- discovery -------------------------------------------------------

        std::vector<fs::path> findTestFiles(const Project &project) {
            std::vector<fs::path> files;
            const fs::path root = project.manifest.parent_path() / "tests";
            std::error_code error;
            if (!fs::is_directory(root, error))
                return files;
            for (const auto &entry : fs::recursive_directory_iterator{root, fs::directory_options::skip_permission_denied, error})
                if (entry.is_regular_file() && entry.path().filename().string().ends_with(".test.luau"))
                    files.push_back(entry.path());
            std::ranges::sort(files);
            return files;
        }

        // Runs each file once in a headless engine (no project started): the
        // file's top level only registers its tests and their options.
        std::vector<DiscoveredTest> discover(const Project &project, const RunnerOptions &options, std::ostream &out) {
            std::vector<DiscoveredTest> tests;
            const EngineSetup setup{.project = project, .options = options, .out = out, .captureRoot = {}, .workers = 1};
            for (const fs::path &file : findTestFiles(project)) {
                DiscoveredTest base;
                base.file = file;
                base.fileName = file.lexically_relative(project.manifest.parent_path()).generic_string();
                Session session;
                session.discovering = true;
                session.discovered = &tests;
                session.fileTemplate = &base;
                session.clockBase = wallSeconds();
                auto participant = std::make_unique<Participant>();
                participant->role = "standalone";
                participant->label = "discovery";
                participant->session = &session;
                std::string failure;
                const std::size_t before = tests.size();
                try {
                    makeEngine(*participant, EngineConfig{.headless = true}, setup);
                    failure = participant->engine->scripting().execute(readFile(file), base.fileName);
                    if (failure.empty() && !participant->errors.empty()) failure = participant->errors.front();
                } catch (const std::exception &error) {
                    failure = error.what();
                }
                if (!failure.empty()) {
                    tests.resize(before);   // a half-registered file counts as one load failure
                    base.id = "(load)";
                    base.fullName = base.fileName + " (load)";
                    base.loadError = failure;
                    tests.push_back(base);
                }
            }
            return tests;
        }

        // ---- running one test -----------------------------------------------

        std::string participantsOf(const TestOptions &options) {
            if (options.scenario == "network")
                return "server + " + std::to_string(options.clients) + (options.clients == 1 ? " client" : " clients");
            return options.scenario;
        }

        TestResult runOne(const Project &project, const DiscoveredTest &test, const RunnerOptions &options,
                          const fs::path &outputRoot, std::ostream &out) {
            TestResult result{.test = &test, .where = participantsOf(test.options)};
            const auto started = Clock::now();
            const auto fail = [&](std::string message) {
                result.outcome = Outcome::Fail;
                result.message = std::move(message);
            };

            Session session;
            session.selected = test.id;
            session.scenario = test.options.scenario;
            session.clients = test.options.scenario == "network" ? test.options.clients : 0;
            session.clockBase = wallSeconds();

            const fs::path captureRoot = outputRoot / slug(test.fullName);
            std::error_code ignored;
            fs::remove_all(captureRoot, ignored);
            const EngineSetup setup{.project = project, .options = options, .out = out, .captureRoot = captureRoot,
                                    .workers = test.options.workers};
            const StartOptions start{.loadScene = test.options.setup != "empty",
                                     .runEntryScript = test.options.setup == "project"};
            const auto add = [&](std::string role, const int index, std::string label) -> Participant & {
                auto participant = std::make_unique<Participant>();
                participant->role = std::move(role);
                participant->index = index;
                participant->label = std::move(label);
                participant->session = &session;
                session.participants.push_back(std::move(participant));
                return *session.participants.back();
            };
            const auto boot = [&](Participant &participant) {
                const std::string why = participant.engine->startProject(project, start);
                if (!why.empty())
                    throw std::runtime_error(participant.label + " failed to start: " + why);
                if (!participant.errors.empty())
                    throw std::runtime_error(participant.label + " failed to start: " + participant.errors.front());
            };
            const auto stepAll = [&] {
                bool anyWindow = false;
                for (const auto &participant : session.participants)
                    anyWindow = anyWindow || !participant->engine->isHeadless();
                if (options.show && anyWindow) platform::Window::pollEvents();
                for (const auto &participant : session.participants) {
                    participant->engine->step(static_cast<float>(kFrameSeconds));
                    if (options.show && !participant->engine->isHeadless())
                        participant->engine->render();
                }
                session.time += kFrameSeconds;
            };
            const auto firstError = [&]() -> std::string {
                for (const auto &participant : session.participants)
                    if (!participant->errors.empty())
                        return "[" + participant->label + "] " + participant->errors.front();
                return {};
            };

            try {
                const std::string &scenario = test.options.scenario;
                if (scenario == "standalone") {
                    Participant &p = add("standalone", 0, "standalone");
                    makeEngine(p, EngineConfig{}, setup);
                    boot(p);
                } else if (scenario == "server") {
                    Participant &p = add("server", 0, "server");
                    makeEngine(p, EngineConfig{.headless = true, .netRole = NetworkService::Role::Server, .netPort = 0},
                               setup);
                    boot(p);
                } else if (scenario == "client") {
                    // A client's half with nobody to talk to: shared + client
                    // scripts only, exactly what a client build may require.
                    Participant &p = add("client", 1, "client");
                    makeEngine(p, EngineConfig{}, setup);
                    p.engine->scripting().setActiveContexts(RunContextMask::ClientBuild);
                    boot(p);
                } else {
                    Participant &server = add("server", 0, "server");
                    makeEngine(server, EngineConfig{.headless = true, .netRole = NetworkService::Role::Server,
                                                    .netPort = 0, .maxPlayers = static_cast<unsigned>(kMaxClients)},
                               setup);
                    boot(server);
                    const std::uint16_t port = server.engine->network()->port();
                    if (port == 0)
                        throw std::runtime_error("the server did not open a port");
                    for (int i = 1; i <= test.options.clients; ++i) {
                        Participant &client = add("client", i, "client " + std::to_string(i));
                        makeEngine(client, EngineConfig{.netRole = NetworkService::Role::Client,
                                                        .netServer = "127.0.0.1:" + std::to_string(port),
                                                        .playerName = "Client" + std::to_string(i)},
                                   setup);
                        (void) client.engine->network()->ConnectFailed.connect(
                            [&client](std::string why) { client.errors.push_back("could not connect: " + why); });
                        boot(client);
                    }
                    // Join before any test code runs: every client has a
                    // player id and the server sees all of them.
                    const auto allIn = [&] {
                        if (server.engine->network()->players().size() != static_cast<std::size_t>(test.options.clients))
                            return false;
                        for (std::size_t i = 1; i < session.participants.size(); ++i)
                            if (session.participants[i]->engine->network()->localPlayer() == 0)
                                return false;
                        return true;
                    };
                    const auto joinDeadline = Clock::now() + std::chrono::seconds{20};
                    while (!allIn() && Clock::now() < joinDeadline && firstError().empty()) {
                        stepAll();
                        // The join is a real UDP handshake: give the packets a moment.
                        std::this_thread::sleep_for(std::chrono::milliseconds{1});
                    }
                    if (const std::string error = firstError(); !error.empty())
                        throw std::runtime_error(error);
                    if (!allIn())
                        throw std::runtime_error("the clients did not join: the server sees " +
                                                 std::to_string(server.engine->network()->players().size()) + " of " +
                                                 std::to_string(test.options.clients));
                }

                // The test file in every participant, then the selected test's bodies.
                const std::string source = readFile(test.file);
                for (const auto &participant : session.participants) {
                    const std::string error = participant->engine->scripting().execute(source, test.fileName);
                    if (!error.empty())
                        throw std::runtime_error("[" + participant->label + "] " + error);
                }
                session.testStart = session.time;
                for (const auto &participant : session.participants) {
                    const std::string error = participant->engine->scripting().execute(
                        "require(\"york/test\")._start()", "york/test-start");
                    if (!error.empty())
                        throw std::runtime_error("[" + participant->label + "] " + error);
                }

                Speed speed = options.speed.value_or(test.options.speed.value_or(Speed::Asap));
                auto anchorWall = Clock::now();
                double anchorSim = session.time;
                for (;;) {
                    if (const std::string error = firstError(); !error.empty()) {
                        fail("script error " + error);
                        break;
                    }
                    bool allDone = true;
                    for (const auto &participant : session.participants)
                        allDone = allDone && participant->finished;
                    bool anyFailed = false;
                    for (const auto &participant : session.participants)
                        anyFailed = anyFailed || (participant->finished && participant->status == "fail");
                    if (allDone || anyFailed)
                        break;
                    if (session.time - session.testStart >= test.options.timeout) {
                        std::string waiting;
                        for (const auto &participant : session.participants)
                            if (!participant->finished)
                                waiting += (waiting.empty() ? "" : ", ") + participant->label;
                        fail("timed out after " + formatSeconds(test.options.timeout) +
                             " simulated seconds, still running: " + waiting);
                        break;
                    }
                    if (session.speedRequest) {
                        if (!options.speed) speed = *session.speedRequest;
                        session.speedRequest.reset();
                        anchorWall = Clock::now();
                        anchorSim = session.time;
                    }
                    if (speed == Speed::Realtime)
                        std::this_thread::sleep_until(anchorWall + std::chrono::duration_cast<Clock::duration>(
                                                          std::chrono::duration<double>(session.time - anchorSim)));
                    stepAll();
                }

                if (result.outcome != Outcome::Fail) {
                    bool anySkip = false, anyRan = false;
                    for (const auto &participant : session.participants) {
                        if (participant->status == "fail") {
                            fail("[" + participant->label + "] " + participant->message);
                            break;
                        }
                        if (participant->status == "skip") {
                            anySkip = true;
                            result.message = participant->message;
                        }
                        if (participant->status != "idle") anyRan = true;
                    }
                    if (result.outcome != Outcome::Fail) {
                        if (!anyRan)
                            fail("no body ran: the test gives none for the roles of the \"" + test.options.scenario +
                                 "\" scenario");
                        else if (anySkip)
                            result.outcome = Outcome::Skip;
                    }
                }
            } catch (const std::exception &error) {
                fail(error.what());
            }

            result.simulatedSeconds = session.time - session.testStart;
            for (const auto &participant : session.participants)
                for (const std::string &line : participant->output)
                    result.output.push_back("[" + participant->label + "] " + line);
            // Clients first, so none sees its server vanish mid-frame.
            while (!session.participants.empty()) {
                session.participants.back()->engine.reset();
                session.participants.pop_back();
            }
            result.wallSeconds = std::chrono::duration<double>(Clock::now() - started).count();
            if (fs::is_empty(captureRoot, ignored)) (void) fs::remove(captureRoot, ignored);
            return result;
        }

        // ---- reporting -------------------------------------------------------

        // Drops the framework's own stack frames from a failure, leaving the
        // lines that point into the game and its tests.
        std::string tidy(const std::string &text) {
            std::istringstream lines{text};
            std::vector<std::string> kept;
            for (std::string line; std::getline(lines, line);) {
                const std::string_view trimmed = std::string_view{line}.substr(
                    std::min(line.find_first_not_of(" \t"), line.size()));
                if (trimmed.starts_with("york/test:") || trimmed.starts_with("york/test-start") ||
                    trimmed == "[C] function York.traceError" || trimmed.starts_with("[C] function register"))
                    continue;
                kept.push_back(line);
            }
            while (!kept.empty() && (kept.back().empty() || kept.back() == "stack backtrace:"))
                kept.pop_back();
            std::string result;
            for (const std::string &line : kept) result += (result.empty() ? "" : "\n") + line;
            return result;
        }

        std::string xmlEscape(const std::string_view text) {
            std::string escaped;
            for (const char c : text) {
                switch (c) {
                    case '&': escaped += "&amp;"; break;
                    case '<': escaped += "&lt;"; break;
                    case '>': escaped += "&gt;"; break;
                    case '"': escaped += "&quot;"; break;
                    default:
                        if (static_cast<unsigned char>(c) < 0x20 && c != '\n' && c != '\t') escaped += ' ';
                        else escaped += c;
                }
            }
            return escaped;
        }

        void writeJunit(const fs::path &file, const std::string &project, const std::vector<TestResult> &results) {
            std::map<std::string, std::vector<const TestResult *>> byFile;
            for (const TestResult &result : results) byFile[result.test->fileName].push_back(&result);
            std::ostringstream xml;
            xml << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<testsuites name=\"" << xmlEscape(project) << "\">\n";
            for (const auto &[fileName, suite] : byFile) {
                int failures = 0, skipped = 0;
                double seconds = 0.0;
                for (const TestResult *result : suite) {
                    failures += result->outcome == Outcome::Fail;
                    skipped += result->outcome == Outcome::Skip;
                    seconds += result->wallSeconds;
                }
                xml << "  <testsuite name=\"" << xmlEscape(fileName) << "\" tests=\"" << suite.size()
                    << "\" failures=\"" << failures << "\" skipped=\"" << skipped << "\" time=\"" << seconds << "\">\n";
                for (const TestResult *result : suite) {
                    xml << "    <testcase classname=\"" << xmlEscape(fileName) << "\" name=\""
                        << xmlEscape(result->test->id) << "\" time=\"" << result->wallSeconds << "\"";
                    if (result->outcome == Outcome::Pass) {
                        xml << "/>\n";
                        continue;
                    }
                    xml << ">\n";
                    if (result->outcome == Outcome::Skip) {
                        xml << "      <skipped message=\"" << xmlEscape(result->message) << "\"/>\n";
                    } else {
                        const std::string firstLine = result->message.substr(0, result->message.find('\n'));
                        xml << "      <failure message=\"" << xmlEscape(firstLine) << "\">"
                            << xmlEscape(result->message) << "</failure>\n";
                        if (!result->output.empty()) {
                            xml << "      <system-out>";
                            for (const std::string &line : result->output) xml << xmlEscape(line) << '\n';
                            xml << "</system-out>\n";
                        }
                    }
                    xml << "    </testcase>\n";
                }
                xml << "  </testsuite>\n";
            }
            xml << "</testsuites>\n";
            if (file.has_parent_path()) fs::create_directories(file.parent_path());
            std::ofstream stream{file, std::ios::binary};
            if (!stream) throw std::runtime_error("cannot write " + file.string());
            stream << xml.str();
        }

        std::string seconds(const double value) {
            std::ostringstream text;
            text << std::fixed << std::setprecision(value < 10.0 ? 2 : 1) << value << " s";
            return text.str();
        }

        void indent(std::ostream &out, const std::string &text, const char *prefix) {
            std::istringstream lines{text};
            for (std::string line; std::getline(lines, line);) out << prefix << line << '\n';
        }

        bool selected(const DiscoveredTest &test, const std::vector<std::string> &filters) {
            if (filters.empty()) return true;
            return std::ranges::any_of(filters, [&](const std::string &filter) {
                return test.fullName.find(filter) != std::string::npos;
            });
        }

        // Restores the renderer's log verbosity however the run ends.
        struct QuietLogs {
            QuietLogs() { util::Logger::setQuiet(true); }
            ~QuietLogs() { util::Logger::setQuiet(false); }
        };
    }

    int runTests(const RunnerOptions &options, std::ostream &out) {
        const QuietLogs quiet;
        Project project;
        try {
            // A project folder works as well as its manifest.
            fs::path manifest = options.manifest;
            if (fs::is_directory(manifest)) {
                fs::path found;
                for (const auto &entry : fs::directory_iterator{manifest})
                    if (entry.path().extension() == ".yorkproj") {
                        if (!found.empty())
                            throw std::runtime_error(manifest.string() + " holds more than one .yorkproj; name one");
                        found = entry.path();
                    }
                if (found.empty())
                    throw std::runtime_error("no .yorkproj in " + manifest.string());
                manifest = found;
            }
            project = ProjectManager::open(manifest);
        } catch (const std::exception &error) {
            out << "york test: " << error.what() << '\n';
            return 2;
        }
        const fs::path outputRoot = options.outputDirectory.empty()
            ? project.manifest.parent_path() / ".york" / "test-out" : options.outputDirectory;

        std::vector<DiscoveredTest> tests;
        try {
            tests = discover(project, options, out);
        } catch (const std::exception &error) {
            out << "york test: " << error.what() << '\n';
            return 2;
        }
        if (tests.empty()) {
            out << "york test: no tests found (add files named *.test.luau under "
                << (project.manifest.parent_path() / "tests").string() << ")\n";
            return 1;
        }
        std::vector<const DiscoveredTest *> chosen;
        for (const DiscoveredTest &test : tests)
            if (selected(test, options.filters)) chosen.push_back(&test);
        if (chosen.empty()) {
            out << "york test: no test matches the filter\n";
            return 1;
        }

        if (options.listOnly) {
            for (const DiscoveredTest *test : chosen) {
                out << test->fullName;
                if (!test->loadError.empty()) out << "  [does not load]";
                else out << "  [" << participantsOf(test->options) << (test->skipped ? ", skipped" : "") << "]";
                out << '\n';
            }
            return 0;
        }

        std::size_t files = 0;
        {
            std::string last;
            for (const DiscoveredTest *test : chosen)
                if (test->fileName != last) { ++files; last = test->fileName; }
        }
        out << "york test: " << project.name << ", " << chosen.size() << (chosen.size() == 1 ? " test" : " tests")
            << " in " << files << (files == 1 ? " file" : " files");
        if (options.speed) out << " (speed: " << speedName(*options.speed) << ")";
        out << "\n\n";

        std::vector<TestResult> results;
        const auto started = Clock::now();
        for (const DiscoveredTest *test : chosen) {
            TestResult result;
            if (!test->loadError.empty()) {
                result = TestResult{.test = test, .outcome = Outcome::Fail, .message = test->loadError, .where = "load"};
            } else if (test->skipped) {
                result = TestResult{.test = test, .outcome = Outcome::Skip, .where = participantsOf(test->options)};
            } else {
                if (options.verbose) out << "RUN   " << test->fullName << '\n';
                result = runOne(project, *test, options, outputRoot, out);
            }
            const char *tag = result.outcome == Outcome::Pass ? "PASS" : result.outcome == Outcome::Fail ? "FAIL" : "SKIP";
            out << tag << "  " << test->fullName << "  [" << result.where;
            if (result.outcome != Outcome::Skip && test->loadError.empty())
                out << ", " << seconds(result.simulatedSeconds) << " simulated in " << seconds(result.wallSeconds);
            out << "]\n";
            if (result.outcome == Outcome::Skip && !result.message.empty())
                indent(out, result.message, "      ");
            if (result.outcome == Outcome::Fail) {
                result.message = tidy(result.message);
                indent(out, result.message, "      ");
                if (!options.verbose && !result.output.empty()) {
                    out << "      output:\n";
                    const std::size_t from = result.output.size() > 40 ? result.output.size() - 40 : 0;
                    if (from > 0) out << "        ... (" << from << " earlier lines)\n";
                    for (std::size_t i = from; i < result.output.size(); ++i)
                        indent(out, tidy(result.output[i]), "        ");
                }
            }
            out.flush();
            results.push_back(std::move(result));
        }

        int passed = 0, failed = 0, skipped = 0;
        for (const TestResult &result : results) {
            passed += result.outcome == Outcome::Pass;
            failed += result.outcome == Outcome::Fail;
            skipped += result.outcome == Outcome::Skip;
        }
        out << '\n' << results.size() << (results.size() == 1 ? " test: " : " tests: ") << passed << " passed, "
            << failed << " failed, " << skipped << " skipped ("
            << seconds(std::chrono::duration<double>(Clock::now() - started).count()) << ")\n";
        if (fs::is_directory(outputRoot) && !fs::is_empty(outputRoot))
            out << "images: " << outputRoot.string() << '\n';
        if (!options.junitFile.empty()) {
            try {
                writeJunit(options.junitFile, project.name, results);
                out << "junit: " << options.junitFile.string() << '\n';
            } catch (const std::exception &error) {
                out << "york test: " << error.what() << '\n';
                return 2;
            }
        }
        if (failed > 0) return 1;
        if (passed == 0) return 77;
        return 0;
    }

    int runTestCommand(const int argc, char **argv, const int first, std::ostream &out) {
        RunnerOptions options;
        for (int i = first; i < argc; ++i) {
            const std::string_view arg{argv[i]};
            const auto value = [&](const char *flag) -> const char * {
                if (i + 1 >= argc) throw std::invalid_argument(std::string{flag} + " needs a value");
                return argv[++i];
            };
            if (arg == "--speed") {
                const char *name = value("--speed");
                options.speed = parseSpeed(name);
                if (!options.speed) throw std::invalid_argument("--speed must be asap or realtime");
            } else if (arg == "--realtime") {
                options.speed = Speed::Realtime;
            } else if (arg == "--asap") {
                options.speed = Speed::Asap;
            } else if (arg == "--out") {
                options.outputDirectory = value("--out");
            } else if (arg == "--junit") {
                options.junitFile = value("--junit");
            } else if (arg == "--list") {
                options.listOnly = true;
            } else if (arg == "--verbose" || arg == "-v") {
                options.verbose = true;
            } else if (arg == "--show") {
                options.show = true;
            } else if (arg.starts_with("--")) {
                throw std::invalid_argument("unknown option " + std::string{arg});
            } else if (options.manifest.empty()) {
                options.manifest = std::string{arg};
            } else {
                options.filters.emplace_back(arg);
            }
        }
        if (options.manifest.empty()) throw std::invalid_argument("missing <project.yorkproj>");
        return runTests(options, out);
    }
}
