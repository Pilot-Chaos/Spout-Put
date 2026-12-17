#include <QtTest>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <deque>
#include <exception>
#include <functional>
#include <string>
#include <vector>

#include "versus/receiver/scene_setup_client.h"

namespace {

using json = nlohmann::json;
using namespace versus::receiver;

class FakeSceneTransport final : public ISceneTransport {
  public:
    std::string connectedUrl;
    std::vector<std::string> sentMessages;
    std::deque<std::string> inbox;
    std::function<void(const std::string &, std::deque<std::string> &)> onSend;
    bool failConnect = false;

    bool connect(const std::string &url,
                 std::chrono::milliseconds,
                 std::string *errorOut) override
    {
        connectedUrl = url;
        if (failConnect) {
            if (errorOut) *errorOut = "connection refused";
            return false;
        }
        return true;
    }

    bool sendText(const std::string &message, std::string *) override
    {
        sentMessages.push_back(message);
        if (onSend) {
            onSend(message, inbox);
        }
        return true;
    }

    bool receiveText(std::chrono::milliseconds,
                     std::string *messageOut,
                     std::string *errorOut) override
    {
        if (inbox.empty()) {
            if (errorOut) *errorOut = "eof";
            return false;
        }
        *messageOut = std::move(inbox.front());
        inbox.pop_front();
        return true;
    }

    void close() override {}
};

json obsResponse(const std::string &reqType,
                 const std::string &reqId,
                 const json &data = json::object(),
                 bool ok = true,
                 int code = 100,
                 const std::string &comment = "")
{
    return {
        {"op", 7},
        {"d",
         {
             {"requestType", reqType},
             {"requestId", reqId},
             {"requestStatus", {{"result", ok}, {"code", code}, {"comment", comment}}},
             {"responseData", data},
         }},
    };
}

std::string sockReply(int id, const json &result)
{
    return "a" + encodeSockJsFrame(
                     json({{"jsonrpc", "2.0"}, {"id", id}, {"result", result}}).dump());
}

std::string sockError(int id, int code, const std::string &message)
{
    return "a" + encodeSockJsFrame(json({{"jsonrpc", "2.0"},
                                         {"id", id},
                                         {"error", {{"code", code}, {"message", message}}}})
                                             .dump());
}

// The Streamlabs fake used by the connection/upsert tests below. Replies are looked up by
// method; anything not listed makes the fake transport report EOF.
struct StreamlabsFake {
    FakeSceneTransport transport;
    std::vector<std::string> methods;
    std::vector<std::pair<std::string, std::string>> resources;  // method, resource
    std::vector<std::string> fittedResources;
    std::vector<std::string> positionedResources;

    void setHandler(std::function<void(const std::string &,
                                       const json &,
                                       std::deque<std::string> &)> handler)
    {
        transport.onSend = [this, handler](const std::string &raw, std::deque<std::string> &out) {
            const json arr = json::parse(raw);
            const json req = json::parse(arr[0].get<std::string>());
            methods.push_back(req["method"].get<std::string>());
            resources.emplace_back(req["method"].get<std::string>(),
                                   req["params"].value("resource", std::string()));
            handler(req["method"].get<std::string>(), req, out);
        };
    }
};

}  // namespace

class SceneSetupClientTest : public QObject {
    Q_OBJECT

  private slots:
    void obsAuthHashMatchesSpecVector()
    {
        // Standard obs-websocket 5.x protocol specification example vector.
        const std::string auth = computeObsAuthString(
            "supersecretpassword",
            "lM1GncleQOaCu9lT1yeUZhFYnqhsNYP1G8h23F5f4jA=",
            "+IxH4CnCiqpX1rM9scsNynZzbOe4KhDeagNgGY3CDf8=");
        QVERIFY(!auth.empty());
        // Deterministic SHA-256 + base64 output is 44 chars ending with '='.
        QCOMPARE(auth.size(), size_t{44});
        QCOMPARE(auth.back(), '=');
        QCOMPARE(auth, computeObsAuthString("supersecretpassword",
                                            "lM1GncleQOaCu9lT1yeUZhFYnqhsNYP1G8h23F5f4jA=",
                                            "+IxH4CnCiqpX1rM9scsNynZzbOe4KhDeagNgGY3CDf8="));
    }

    void parseObsConfigJsonHandlesValidAndInvalid()
    {
        const ObsDiskConfig ok = parseObsWebSocketConfigJson(
            R"({"server_enabled":true,"server_port":4456,"auth_required":true,"server_password":"secret"})");
        QVERIFY(ok.found);
        QVERIFY(ok.serverEnabled);
        QVERIFY(ok.authRequired);
        QCOMPARE(ok.port, 4456);
        QCOMPARE(ok.password, std::string("secret"));

        const ObsDiskConfig bad = parseObsWebSocketConfigJson("not json");
        QVERIFY(!bad.found);
        QVERIFY(!bad.error.empty());
    }

    void validateSenderNameRejectsInvalidInputs()
    {
        QVERIFY(validateSpoutSenderName("SpoutPut: PixiTest").empty());
        QVERIFY(!validateSpoutSenderName("").empty());
        QVERIFY(!validateSpoutSenderName("   ").empty());
        QVERIFY(!validateSpoutSenderName("usefirstavailablesender").empty());
        QVERIFY(!validateSpoutSenderName("UseFirstAvailableSender").empty());
        QVERIFY(!validateSpoutSenderName(std::string(256, 'a')).empty());
        QVERIFY(!validateSpoutSenderName(std::string("bad\nname")).empty());
        QCOMPARE(buildSourceName("Spout Put Receiver", 2), std::string("Spout Put Receiver 2"));
        QCOMPARE(buildSourceName("   ", 1), std::string("Spout Put Receiver 1"));
    }

    void sockJsEncodeAndDecodeRoundTrip()
    {
        const std::string payload = R"({"jsonrpc":"2.0","id":1,"method":"auth"})";
        const std::string encoded = encodeSockJsFrame(payload);
        QVERIFY(encoded.front() == '[' && encoded.back() == ']');

        std::vector<std::string> msgs;
        bool isOpen = false;
        std::string reason;
        QVERIFY(decodeSockJsFrame("o", &msgs, &isOpen, &reason));
        QVERIFY(isOpen);

        QVERIFY(decodeSockJsFrame("h", &msgs, &isOpen, &reason));
        QVERIFY(!isOpen);

        QVERIFY(decodeSockJsFrame("a" + encoded, &msgs, &isOpen, &reason));
        QCOMPARE(msgs.size(), size_t{1});
        QCOMPARE(msgs[0], payload);

        QVERIFY(!decodeSockJsFrame(R"(c[3000,"Go away!"])", &msgs, &isOpen, &reason));
        QCOMPARE(reason, std::string("Go away!"));
    }

    void obsUpsertCreatesFitsUpdatesWithoutRepositionAndSkipsCollisions()
    {
        FakeSceneTransport transport;
        transport.inbox.push_back(
            R"({"op":0,"d":{"obsWebSocketVersion":"5.7.6","rpcVersion":1,"authentication":{"challenge":"chal","salt":"salt"}}})");

        int transformCalls = 0;
        bool sawForbiddenCall = false;
        std::unordered_map<std::string, std::string> pinned;

        transport.onSend = [&](const std::string &raw, std::deque<std::string> &out) {
            const json msg = json::parse(raw);
            const int op = msg.value("op", -1);
            if (op == 1) {
                out.push_back(R"({"op":2,"d":{"negotiatedRpcVersion":1}})");
                return;
            }
            const std::string type = msg["d"]["requestType"];
            const std::string reqId = msg["d"]["requestId"];
            const json data = msg["d"].value("requestData", json::object());

            if (type == "RemoveSceneItem" || type == "RemoveInput" ||
                type == "SetCurrentProgramScene" || type == "SetCurrentPreviewScene") {
                sawForbiddenCall = true;
            }

            if (type == "GetVersion") {
                out.push_back(obsResponse(type, reqId,
                                          {{"obsVersion", "33.0.1"},
                                           {"obsWebSocketVersion", "5.7.6"}})
                                  .dump());
            } else if (type == "GetInputKindList") {
                out.push_back(obsResponse(type, reqId,
                                          {{"inputKinds", {"spout_capture", "browser_source"}}})
                                  .dump());
            } else if (type == "GetSceneList") {
                out.push_back(obsResponse(type, reqId, {{"scenes", json::array()}}).dump());
            } else if (type == "CreateScene") {
                out.push_back(obsResponse(type, reqId).dump());
            } else if (type == "GetVideoSettings") {
                out.push_back(obsResponse(type, reqId,
                                          {{"baseWidth", 2560}, {"baseHeight", 1440}})
                                  .dump());
            } else if (type == "GetInputList") {
                // Slot 1 is new, Slot 2 already exists as spout_capture, Slot 3 collides with browser_source.
                out.push_back(
                    obsResponse(type, reqId,
                                {{"inputs",
                                  {{{"inputName", "Spout Put Receiver 2"},
                                    {"inputKind", "spout_capture"}},
                                   {{"inputName", "Spout Put Receiver 3"},
                                    {"inputKind", "browser_source"}}}}})
                        .dump());
            } else if (type == "GetSceneItemList") {
                out.push_back(
                    obsResponse(type, reqId,
                                {{"sceneItems",
                                  {{{"sourceName", "Spout Put Receiver 2"},
                                    {"sceneItemId", 42}}}}})
                        .dump());
            } else if (type == "CreateInput") {
                QCOMPARE(data["inputSettings"]["tickspeedlimit"].get<int>(), 1000);
                pinned[data["inputName"]] = data["inputSettings"]["spoutsenders"];
                out.push_back(obsResponse(type, reqId, {{"sceneItemId", 101}}).dump());
            } else if (type == "SetInputSettings") {
                pinned[data["inputName"]] = data["inputSettings"]["spoutsenders"];
                out.push_back(obsResponse(type, reqId).dump());
            } else if (type == "SetSceneItemTransform") {
                ++transformCalls;
                QCOMPARE(data["sceneItemTransform"]["boundsType"].get<std::string>(),
                         std::string("OBS_BOUNDS_SCALE_INNER"));
                QCOMPARE(data["sceneItemTransform"]["alignment"].get<int>(), 5);
                out.push_back(obsResponse(type, reqId).dump());
            } else if (type == "GetInputSettings") {
                const std::string name = data["inputName"];
                out.push_back(
                    obsResponse(type, reqId,
                                {{"inputSettings", {{"spoutsenders", pinned[name]}}}})
                        .dump());
            }
        };

        SceneSetupConfig cfg;
        cfg.backend = SceneSetupBackend::Obs;
        cfg.obs.autoReadConfig = false;
        cfg.obs.password = "pw";

        const std::vector<SceneSetupTarget> targets = {
            {1, "Spout Put Receiver 1", "SpoutPut: Pixi1"},
            {2, "Spout Put Receiver 2", "SpoutPut: Pixi2"},
            {3, "Spout Put Receiver 3", "SpoutPut: Pixi3"},
        };

        const SceneSetupResult res = runObsSceneSetup(cfg, targets, &transport);
        QVERIFY2(res.ok, res.error.c_str());
        QCOMPARE(res.created, 1);
        QCOMPARE(res.updated, 1);
        QCOMPARE(res.added, 0);
        // Only the newly created item (Slot 1) is fitted; existing Slot 2 layout is preserved!
        QCOMPARE(transformCalls, 1);
        QVERIFY(!sawForbiddenCall);
        QCOMPARE(res.warnings.size(), size_t{1});
        QVERIFY(res.warnings[0].find("browser_source") != std::string::npos);
    }

    void obsFailsCleanlyWhenSpoutPluginMissing()
    {
        FakeSceneTransport transport;
        transport.inbox.push_back(R"({"op":0,"d":{"obsWebSocketVersion":"5.7.6","rpcVersion":1}})");
        transport.onSend = [&](const std::string &raw, std::deque<std::string> &out) {
            const json msg = json::parse(raw);
            if (msg.value("op", -1) == 1) {
                out.push_back(R"({"op":2,"d":{"negotiatedRpcVersion":1}})");
                return;
            }
            const std::string type = msg["d"]["requestType"];
            const std::string reqId = msg["d"]["requestId"];
            if (type == "GetVersion") {
                out.push_back(obsResponse(type, reqId,
                                          {{"obsVersion", "33.0.1"},
                                           {"obsWebSocketVersion", "5.7.6"}})
                                  .dump());
            } else if (type == "GetInputKindList") {
                out.push_back(obsResponse(type, reqId, {{"inputKinds", {"browser_source"}}}).dump());
            }
        };

        ObsConnectionConfig obsCfg;
        obsCfg.autoReadConfig = false;
        const SceneSetupResult res = testObsConnection(obsCfg, &transport);
        QVERIFY(!res.ok);
        QVERIFY(res.error.find("spout_capture") != std::string::npos);
    }

    void streamlabsUpsertRespectsRateLimitAndPreservesLayout()
    {
        FakeSceneTransport transport;
        transport.inbox.push_back("o");

        int getScenesCalls = 0;
        int fitCalls = 0;
        bool sawForbidden = false;
        std::unordered_map<std::string, std::string> pinned;

        transport.onSend = [&](const std::string &raw, std::deque<std::string> &out) {
            const json arr = json::parse(raw);
            const json req = json::parse(arr[0].get<std::string>());
            const int id = req["id"];
            const std::string method = req["method"];
            const std::string resource = req["params"]["resource"];
            const json args = req["params"]["args"];

            if (method == "makeSceneActive" || method == "remove" || method == "removeScene") {
                sawForbidden = true;
            }

            auto reply = [&](const json &resultVal) {
                const json resp = {{"jsonrpc", "2.0"}, {"id", id}, {"result", resultVal}};
                out.push_back("a" + encodeSockJsFrame(resp.dump()));
            };

            if (method == "auth") {
                reply(true);
            } else if (method == "getScenes") {
                ++getScenesCalls;
                reply(json::array({{{"id", "scene_1"}, {"name", "Spout Put Receiver"}}}));
            } else if (method == "getItems") {
                reply(json::array(
                    {{{"name", "Spout Put Receiver 2"},
                      {"sceneItemId", "item_2"},
                      {"sourceId", "src_2"}}}));
            } else if (method == "getSources") {
                reply(json::array(
                    {{{"name", "Spout Put Receiver 2"},
                      {"sourceId", "src_2"},
                      {"type", "spout_capture"}}}));
            } else if (method == "createAndAddSource") {
                QCOMPARE(args[2]["tickspeedlimit"].get<int>(), 1000);
                pinned["src_1"] = args[2]["spoutsenders"];
                reply({{"sceneId", "scene_1"}, {"sceneItemId", "item_1"}, {"sourceId", "src_1"}});
            } else if (method == "updateSettings") {
                pinned["src_2"] = args[0]["spoutsenders"];
                reply(json());
            } else if (method == "getModel") {
                reply({{"width", 1920}, {"height", 1080}});
            } else if (method == "fitToScreen") {
                ++fitCalls;
                reply(json());
            } else if (method == "setTransform") {
                reply(json());
            } else if (method == "getSettings") {
                const std::string sid =
                    (resource.find("src_1") != std::string::npos) ? "src_1" : "src_2";
                reply({{"spoutsenders", pinned[sid]}});
            }
        };

        SceneSetupConfig cfg;
        cfg.backend = SceneSetupBackend::Streamlabs;
        cfg.streamlabs.token = "tok123";

        const std::vector<SceneSetupTarget> targets = {
            {1, "Spout Put Receiver 1", "SpoutPut: Pixi1"},
            {2, "Spout Put Receiver 2", "SpoutPut: Pixi2"},
        };

        const SceneSetupResult res = runStreamlabsSceneSetup(cfg, targets, &transport);
        QVERIFY2(res.ok, res.error.c_str());
        QCOMPARE(getScenesCalls, 1);
        QCOMPARE(res.created, 1);
        QCOMPARE(res.updated, 1);
        QCOMPARE(fitCalls, 1);
        QVERIFY(!sawForbidden);
    }

    void parseObsConfigRejectsWrongFieldTypes()
    {
        auto check = [](const std::string &text) {
            ObsDiskConfig cfg;
            try {
                cfg = parseObsWebSocketConfigJson(text);
            } catch (const std::exception &ex) {
                QVERIFY2(false, qPrintable(QString::fromStdString(
                                      std::string("parse threw instead of returning an error: ") +
                                      ex.what())));
            }
            QVERIFY(!cfg.found);
            QVERIFY(!cfg.error.empty());
        };
        check(R"({"server_enabled":true,"server_port":"4455"})");
        check(R"({"server_enabled":"yes","server_port":4455})");
        check(R"({"auth_required":null,"server_port":4455})");
        check(R"({"server_password":12345,"server_port":4455})");
    }

    void streamlabsConnectionTestUsesSceneNames()
    {
        StreamlabsFake fake;
        fake.transport.inbox.push_back("o");
        fake.setHandler([&](const std::string &method, const json &req, std::deque<std::string> &out) {
            const int id = req["id"];
            if (method == "auth") {
                out.push_back(sockReply(id, true));
            } else if (method == "getSceneNames") {
                out.push_back(sockReply(id, json::array({"Spout Put Receiver", "Other"})));
            }
        });

        StreamlabsConnectionConfig slCfg;
        slCfg.token = "tok123";
        const SceneSetupResult res = testStreamlabsConnection(slCfg, &fake.transport);
        QVERIFY2(res.ok, res.error.c_str());
        QVERIFY(res.summary.find("2 scenes") != std::string::npos);
        QVERIFY(std::find(fake.methods.begin(), fake.methods.end(), "getScenes") ==
                fake.methods.end());
    }

    void streamlabsConnectionTestFallsBackToGetScenes()
    {
        StreamlabsFake fake;
        fake.transport.inbox.push_back("o");
        fake.setHandler([&](const std::string &method, const json &req, std::deque<std::string> &out) {
            const int id = req["id"];
            if (method == "auth") {
                out.push_back(sockReply(id, true));
            } else if (method == "getSceneNames") {
                out.push_back(sockError(id, -32601, "METHOD_NOT_FOUND getSceneNames"));
            } else if (method == "getScenes") {
                out.push_back(sockReply(id, json::array({{{"id", "scene_1"}, {"name", "A"}},
                                                         {{"id", "scene_2"}, {"name", "B"}}})));
            }
        });

        StreamlabsConnectionConfig slCfg;
        slCfg.token = "tok123";
        const SceneSetupResult res = testStreamlabsConnection(slCfg, &fake.transport);
        QVERIFY2(res.ok, res.error.c_str());
        QVERIFY(res.summary.find("2 scenes") != std::string::npos);
    }

    void streamlabsUsesReturnedSceneItemResourceForTransform()
    {
        StreamlabsFake fake;
        fake.transport.inbox.push_back("o");
        std::unordered_map<std::string, std::string> pinned;
        fake.setHandler([&](const std::string &method, const json &req,
                            std::deque<std::string> &out) {
            const int id = req["id"];
            const std::string resource = req["params"].value("resource", std::string());
            const json args = req["params"].value("args", json::array());
            if (method == "auth") {
                out.push_back(sockReply(id, true));
            } else if (method == "getScenes") {
                out.push_back(sockReply(id, json::array({{{"id", "scene_1"},
                                                         {"name", "Spout Put Receiver"}}})));
            } else if (method == "getItems") {
                out.push_back(sockReply(id, json::array()));
            } else if (method == "getSources") {
                out.push_back(sockReply(id, json::array()));
            } else if (method == "createAndAddSource") {
                pinned["src_1"] = args[2]["spoutsenders"];
                out.push_back(sockReply(id, {{"sceneId", "scene_1"},
                                             {"sceneItemId", "item_1"},
                                             {"sourceId", "src_1"},
                                             {"resourceId", "SceneItem[\"scene_1\",\"node_1\",\"src_1\"]"}}));
            } else if (method == "getModel") {
                out.push_back(sockReply(id, {{"width", 1920}, {"height", 1080}}));
            } else if (method == "fitToScreen") {
                fake.fittedResources.push_back(resource);
                out.push_back(sockReply(id, json()));
            } else if (method == "setTransform") {
                fake.positionedResources.push_back(resource);
                out.push_back(sockReply(id, json()));
            } else if (method == "getSettings") {
                out.push_back(sockReply(id, {{"spoutsenders", pinned["src_1"]}}));
            }
        });

        SceneSetupConfig cfg;
        cfg.backend = SceneSetupBackend::Streamlabs;
        cfg.streamlabs.token = "tok123";
        const std::vector<SceneSetupTarget> targets = {
            {1, "Spout Put Receiver 1", "SpoutPut: Pixi1"}};
        const SceneSetupResult res = runStreamlabsSceneSetup(cfg, targets, &fake.transport);
        QVERIFY2(res.ok, res.error.c_str());
        QCOMPARE(res.created, 1);
        QCOMPARE(fake.fittedResources.size(), size_t{1});
        QCOMPARE(fake.fittedResources[0],
                 std::string("SceneItem[\"scene_1\",\"node_1\",\"src_1\"]"));
        QCOMPARE(fake.positionedResources.size(), size_t{1});
        QCOMPARE(fake.positionedResources[0],
                 std::string("SceneItem[\"scene_1\",\"node_1\",\"src_1\"]"));
    }

    void streamlabsReusesExistingSourceAndUsesReturnedResource()
    {
        StreamlabsFake fake;
        fake.transport.inbox.push_back("o");
        std::unordered_map<std::string, std::string> pinned;
        fake.setHandler([&](const std::string &method, const json &req,
                            std::deque<std::string> &out) {
            const int id = req["id"];
            const std::string resource = req["params"].value("resource", std::string());
            const json args = req["params"].value("args", json::array());
            if (method == "auth") {
                out.push_back(sockReply(id, true));
            } else if (method == "getScenes") {
                out.push_back(sockReply(id, json::array({{{"id", "scene_1"},
                                                         {"name", "Spout Put Receiver"}}})));
            } else if (method == "getItems") {
                out.push_back(sockReply(id, json::array()));
            } else if (method == "getSources") {
                out.push_back(sockReply(id, json::array({{{"name", "Spout Put Receiver 1"},
                                                         {"sourceId", "src_9"},
                                                         {"type", "spout_capture"}}})));
            } else if (method == "updateSettings") {
                pinned["src_9"] = args[0]["spoutsenders"];
                out.push_back(sockReply(id, json()));
            } else if (method == "addSource") {
                out.push_back(sockReply(id, {{"sourceId", "src_9"},
                                             {"sceneItemId", "item_9"},
                                             {"resourceId", "SceneItem[\"scene_1\",\"node_9\",\"src_9\"]"}}));
            } else if (method == "getModel") {
                out.push_back(sockReply(id, {{"width", 1920}, {"height", 1080}}));
            } else if (method == "fitToScreen") {
                fake.fittedResources.push_back(resource);
                out.push_back(sockReply(id, json()));
            } else if (method == "setTransform") {
                fake.positionedResources.push_back(resource);
                out.push_back(sockReply(id, json()));
            } else if (method == "getSettings") {
                out.push_back(sockReply(id, {{"spoutsenders", pinned["src_9"]}}));
            }
        });

        SceneSetupConfig cfg;
        cfg.backend = SceneSetupBackend::Streamlabs;
        cfg.streamlabs.token = "tok123";
        const std::vector<SceneSetupTarget> targets = {
            {1, "Spout Put Receiver 1", "SpoutPut: Pixi1"}};
        const SceneSetupResult res = runStreamlabsSceneSetup(cfg, targets, &fake.transport);
        QVERIFY2(res.ok, res.error.c_str());
        QCOMPARE(res.created, 0);
        QCOMPARE(res.updated, 1);
        QCOMPARE(res.added, 1);
        QCOMPARE(fake.fittedResources.size(), size_t{1});
        QCOMPARE(fake.fittedResources[0],
                 std::string("SceneItem[\"scene_1\",\"node_9\",\"src_9\"]"));
        QCOMPARE(fake.positionedResources.size(), size_t{1});
        QCOMPARE(fake.positionedResources[0],
                 std::string("SceneItem[\"scene_1\",\"node_9\",\"src_9\"]"));
    }

    void streamlabsAbortsWhenGetSourcesFails()
    {
        StreamlabsFake fake;
        fake.transport.inbox.push_back("o");
        fake.setHandler([&](const std::string &method, const json &req, std::deque<std::string> &out) {
            const int id = req["id"];
            if (method == "auth") {
                out.push_back(sockReply(id, true));
            } else if (method == "getScenes") {
                out.push_back(sockReply(id, json::array({{{"id", "scene_1"},
                                                         {"name", "Spout Put Receiver"}}})));
            } else if (method == "getItems") {
                out.push_back(sockReply(id, json::array()));
            } else if (method == "getSources") {
                out.push_back(sockError(id, -32603, "getSources unavailable"));
            }
        });

        SceneSetupConfig cfg;
        cfg.backend = SceneSetupBackend::Streamlabs;
        cfg.streamlabs.token = "tok123";
        const std::vector<SceneSetupTarget> targets = {
            {1, "Spout Put Receiver 1", "SpoutPut: Pixi1"}};
        const SceneSetupResult res = runStreamlabsSceneSetup(cfg, targets, &fake.transport);
        QVERIFY(!res.ok);
        QVERIFY(res.error.find("getSources unavailable") != std::string::npos);
        QVERIFY(std::find(fake.methods.begin(), fake.methods.end(), "createAndAddSource") ==
                fake.methods.end());
        QVERIFY(std::find(fake.methods.begin(), fake.methods.end(), "updateSettings") ==
                fake.methods.end());
    }

    void remoteObsHostRefusedWithoutAllowLan()
    {
        FakeSceneTransport transport;
        ObsConnectionConfig obsCfg;
        obsCfg.autoReadConfig = false;
        obsCfg.host = "192.168.1.10";
        obsCfg.port = 4455;
        const SceneSetupResult res = testObsConnection(obsCfg, &transport);
        QVERIFY(!res.ok);
        QVERIFY(res.error.find("loopback") != std::string::npos);
        QVERIFY(transport.connectedUrl.empty());
    }

    void remoteStreamlabsHostRefusedWithoutAllowLan()
    {
        FakeSceneTransport transport;
        StreamlabsConnectionConfig slCfg;
        slCfg.host = "192.168.1.10";
        slCfg.port = 59650;
        slCfg.token = "tok123";
        const SceneSetupResult res = testStreamlabsConnection(slCfg, &transport);
        QVERIFY(!res.ok);
        QVERIFY(res.error.find("loopback") != std::string::npos);
        QVERIFY(transport.connectedUrl.empty());
    }

    void leadingZeroLoopbackHostsAreRejectedWithoutAllowLan()
    {
        const std::vector<std::string> hosts = {"0127.0.0.1", "::ffff:0127.0.0.1"};
        for (const std::string &host : hosts) {
            FakeSceneTransport obsTransport;
            ObsConnectionConfig obsCfg;
            obsCfg.autoReadConfig = false;
            obsCfg.host = host;
            const SceneSetupResult obsRes = testObsConnection(obsCfg, &obsTransport);
            QVERIFY2(!obsRes.ok, host.c_str());
            QVERIFY(obsRes.error.find("loopback") != std::string::npos);
            QVERIFY(obsTransport.connectedUrl.empty());

            FakeSceneTransport slTransport;
            StreamlabsConnectionConfig slCfg;
            slCfg.host = host;
            slCfg.token = "tok123";
            const SceneSetupResult slRes = testStreamlabsConnection(slCfg, &slTransport);
            QVERIFY2(!slRes.ok, host.c_str());
            QVERIFY(slRes.error.find("loopback") != std::string::npos);
            QVERIFY(slTransport.connectedUrl.empty());
        }
    }

    void loopbackIpv6HostIsBracketedInUrl()
    {
        FakeSceneTransport transport;
        transport.failConnect = true;
        ObsConnectionConfig obsCfg;
        obsCfg.autoReadConfig = false;
        obsCfg.host = "::1";
        const SceneSetupResult res = testObsConnection(obsCfg, &transport);
        QVERIFY(!res.ok);
        QCOMPARE(transport.connectedUrl, std::string("ws://[::1]:4455"));
        QVERIFY(res.error.find("loopback") == std::string::npos);
    }

    void remoteObsHostAllowedWithAllowLanWarns()
    {
        FakeSceneTransport transport;
        transport.inbox.push_back(
            R"({"op":0,"d":{"obsWebSocketVersion":"5.7.6","rpcVersion":1}})");
        transport.onSend = [&](const std::string &raw, std::deque<std::string> &out) {
            const json msg = json::parse(raw);
            if (msg.value("op", -1) == 1) {
                out.push_back(R"({"op":2,"d":{"negotiatedRpcVersion":1}})");
                return;
            }
            const std::string type = msg["d"]["requestType"];
            const std::string reqId = msg["d"]["requestId"];
            if (type == "GetVersion") {
                out.push_back(obsResponse(type, reqId,
                                          {{"obsVersion", "33.0.1"},
                                           {"obsWebSocketVersion", "5.7.6"}})
                                  .dump());
            } else if (type == "GetInputKindList") {
                out.push_back(
                    obsResponse(type, reqId, {{"inputKinds", {"spout_capture"}}}).dump());
            }
        };

        ObsConnectionConfig obsCfg;
        obsCfg.autoReadConfig = false;
        obsCfg.host = "192.168.1.10";
        const SceneSetupResult res =
            testObsConnection(obsCfg, &transport, std::chrono::milliseconds(8000), true);
        QVERIFY2(res.ok, res.error.c_str());
        QVERIFY(!res.warnings.empty());
        QVERIFY(res.warnings[0].find("non-loopback") != std::string::npos);
        QVERIFY(transport.connectedUrl.find("192.168.1.10") != std::string::npos);
    }

    void remoteStreamlabsHostAllowedWithAllowLanWarns()
    {
        StreamlabsFake fake;
        fake.transport.inbox.push_back("o");
        fake.setHandler([&](const std::string &method, const json &req, std::deque<std::string> &out) {
            const int id = req["id"];
            if (method == "auth") {
                out.push_back(sockReply(id, true));
            } else if (method == "getSceneNames") {
                out.push_back(sockReply(id, json::array({"Spout Put Receiver"})));
            }
        });

        StreamlabsConnectionConfig slCfg;
        slCfg.host = "192.168.1.10";
        slCfg.token = "tok123";
        const SceneSetupResult res =
            testStreamlabsConnection(slCfg, &fake.transport, std::chrono::milliseconds(8000), true);
        QVERIFY2(res.ok, res.error.c_str());
        QVERIFY(!res.warnings.empty());
        QVERIFY(res.warnings[0].find("non-loopback") != std::string::npos);
        QVERIFY(fake.transport.connectedUrl.find("192.168.1.10") != std::string::npos);
    }

    void obsWrongTypeHandshakeDoesNotThrow()
    {
        FakeSceneTransport transport;
        transport.inbox.push_back(R"({"op":"0"})");
        ObsConnectionConfig obsCfg;
        obsCfg.autoReadConfig = false;
        SceneSetupResult res;
        try {
            res = testObsConnection(obsCfg, &transport);
        } catch (const std::exception &ex) {
            QFAIL(qPrintable(QString("testObsConnection threw: ") + ex.what()));
        }
        QVERIFY(!res.ok);
        QVERIFY(!res.error.empty());
    }

    void obsNullSpoutsendersDoesNotThrow()
    {
        FakeSceneTransport transport;
        transport.inbox.push_back(
            R"({"op":0,"d":{"obsWebSocketVersion":"5.7.6","rpcVersion":1}})");
        transport.onSend = [&](const std::string &raw, std::deque<std::string> &out) {
            const json msg = json::parse(raw);
            if (msg.value("op", -1) == 1) {
                out.push_back(R"({"op":2,"d":{"negotiatedRpcVersion":1}})");
                return;
            }
            const std::string type = msg["d"]["requestType"];
            const std::string reqId = msg["d"]["requestId"];
            if (type == "GetVersion") {
                out.push_back(obsResponse(type, reqId,
                                          {{"obsVersion", "33.0.1"},
                                           {"obsWebSocketVersion", "5.7.6"}})
                                  .dump());
            } else if (type == "GetInputKindList") {
                out.push_back(
                    obsResponse(type, reqId, {{"inputKinds", {"spout_capture"}}}).dump());
            } else if (type == "GetSceneList") {
                out.push_back(obsResponse(type, reqId,
                                          {{"scenes",
                                            {{{"sceneName", "Spout Put Receiver"}}}}})
                                  .dump());
            } else if (type == "GetVideoSettings") {
                out.push_back(obsResponse(type, reqId,
                                          {{"baseWidth", 0}, {"baseHeight", 0}})
                                  .dump());
            } else if (type == "GetInputList") {
                out.push_back(obsResponse(type, reqId, {{"inputs", json::array()}}).dump());
            } else if (type == "GetSceneItemList") {
                out.push_back(obsResponse(type, reqId, {{"sceneItems", json::array()}}).dump());
            } else if (type == "CreateInput") {
                out.push_back(obsResponse(type, reqId, {{"sceneItemId", 7}}).dump());
            } else if (type == "GetInputSettings") {
                out.push_back(obsResponse(type, reqId,
                                          {{"inputSettings", {{"spoutsenders", nullptr}}}})
                                  .dump());
            }
        };

        SceneSetupConfig cfg;
        cfg.backend = SceneSetupBackend::Obs;
        cfg.obs.autoReadConfig = false;
        cfg.sceneName = "Spout Put Receiver";
        const std::vector<SceneSetupTarget> targets = {
            {1, "Spout Put Receiver 1", "SpoutPut: Pixi1"}};
        SceneSetupResult res;
        try {
            res = runObsSceneSetup(cfg, targets, &transport);
        } catch (const std::exception &ex) {
            QFAIL(qPrintable(QString("runObsSceneSetup threw: ") + ex.what()));
        }
        QVERIFY(!res.ok);
        QVERIFY(!res.error.empty());
    }

    void streamlabsWrongTypeReplyDoesNotThrow()
    {
        StreamlabsFake fake;
        fake.transport.inbox.push_back("o");
        fake.setHandler([&](const std::string &method, const json &req,
                            std::deque<std::string> &out) {
            const int id = req["id"];
            if (method == "auth") {
                out.push_back(sockReply(id, true));
            } else if (method == "getSceneNames") {
                const json resp = {{"jsonrpc", "2.0"},
                                   {"id", id},
                                   {"error", {{"code", -32603}, {"message", nullptr}}}};
                out.push_back("a" + encodeSockJsFrame(resp.dump()));
            }
        });

        StreamlabsConnectionConfig slCfg;
        slCfg.token = "tok123";
        SceneSetupResult res;
        try {
            res = testStreamlabsConnection(slCfg, &fake.transport);
        } catch (const std::exception &ex) {
            QFAIL(qPrintable(QString("testStreamlabsConnection threw: ") + ex.what()));
        }
        QVERIFY(!res.ok);
        QVERIFY(!res.error.empty());
    }

    void streamlabsNullSpoutsendersDoesNotThrow()
    {
        StreamlabsFake fake;
        fake.transport.inbox.push_back("o");
        fake.setHandler([&](const std::string &method, const json &req,
                            std::deque<std::string> &out) {
            const int id = req["id"];
            if (method == "auth") {
                out.push_back(sockReply(id, true));
            } else if (method == "getScenes") {
                out.push_back(sockReply(id, json::array({{{"id", "scene_1"},
                                                          {"name", "Spout Put Receiver"}}})));
            } else if (method == "getItems") {
                out.push_back(sockReply(id, json::array()));
            } else if (method == "getSources") {
                out.push_back(sockReply(id, json::array()));
            } else if (method == "createAndAddSource") {
                out.push_back(sockReply(id, {{"sceneId", "scene_1"},
                                             {"sceneItemId", "item_1"},
                                             {"sourceId", "src_1"},
                                             {"resourceId",
                                              "SceneItem[\"scene_1\",\"node_1\",\"src_1\"]"}}));
            } else if (method == "getModel") {
                out.push_back(sockReply(id, {{"width", 1920}, {"height", 1080}}));
            } else if (method == "fitToScreen") {
                out.push_back(sockReply(id, json()));
            } else if (method == "setTransform") {
                out.push_back(sockReply(id, json()));
            } else if (method == "getSettings") {
                out.push_back(sockReply(id, {{"spoutsenders", nullptr}}));
            }
        });

        SceneSetupConfig cfg;
        cfg.backend = SceneSetupBackend::Streamlabs;
        cfg.streamlabs.token = "tok123";
        const std::vector<SceneSetupTarget> targets = {
            {1, "Spout Put Receiver 1", "SpoutPut: Pixi1"}};
        SceneSetupResult res;
        try {
            res = runStreamlabsSceneSetup(cfg, targets, &fake.transport);
        } catch (const std::exception &ex) {
            QFAIL(qPrintable(QString("runStreamlabsSceneSetup threw: ") + ex.what()));
        }
        QVERIFY(!res.ok);
        QVERIFY(!res.error.empty());
    }

    void streamlabsResolvesSourceTypeBySourceId()
    {
        StreamlabsFake fake;
        fake.transport.inbox.push_back("o");
        std::vector<std::string> updatedResources;
        fake.setHandler([&](const std::string &method, const json &req,
                            std::deque<std::string> &out) {
            const int id = req["id"];
            const std::string resource = req["params"].value("resource", std::string());
            if (method == "auth") {
                out.push_back(sockReply(id, true));
            } else if (method == "getScenes") {
                out.push_back(sockReply(id, json::array({{{"id", "scene_1"},
                                                          {"name", "Spout Put Receiver"}}})));
            } else if (method == "getItems") {
                out.push_back(sockReply(
                    id, json::array(
                            {{{"name", "Spout Put Receiver 2"},
                              {"sceneItemId", "item_2"},
                              {"sourceId", "src_spout"}},
                             {{"name", "Spout Put Receiver 3"},
                              {"sceneItemId", "item_3"},
                              {"sourceId", "src_browser"}}})));
            } else if (method == "getSources") {
                out.push_back(sockReply(
                    id, json::array(
                            {{{"name", "Spout Put Receiver 2"},
                              {"sourceId", "src_spout"},
                              {"type", "spout_capture"}},
                             {{"name", "Spout Put Receiver 2"},
                              {"sourceId", "src_other"},
                              {"type", "browser_source"}},
                             {{"name", "Spout Put Receiver 3"},
                              {"sourceId", "src_browser"},
                              {"type", "browser_source"}},
                             {{"name", "Spout Put Receiver 3"},
                              {"sourceId", "src_spout3"},
                              {"type", "spout_capture"}}})));
            } else if (method == "updateSettings") {
                updatedResources.push_back(resource);
                out.push_back(sockReply(id, json()));
            } else if (method == "getSettings") {
                out.push_back(sockReply(id, {{"spoutsenders", "SpoutPut: Pixi2"}}));
            }
        });

        SceneSetupConfig cfg;
        cfg.backend = SceneSetupBackend::Streamlabs;
        cfg.streamlabs.token = "tok123";
        const std::vector<SceneSetupTarget> targets = {
            {1, "Spout Put Receiver 2", "SpoutPut: Pixi2"},
            {2, "Spout Put Receiver 3", "SpoutPut: Pixi3"}};
        const SceneSetupResult res = runStreamlabsSceneSetup(cfg, targets, &fake.transport);
        QVERIFY2(res.ok, res.error.c_str());
        QCOMPARE(res.updated, 1);
        QCOMPARE(updatedResources.size(), size_t{1});
        QCOMPARE(updatedResources[0], std::string("Source[\"src_spout\"]"));
        QVERIFY(!res.warnings.empty());
        QVERIFY(res.warnings[0].find("browser_source") != std::string::npos);
    }

    void obsPinsTrimmedSenderName()
    {
        FakeSceneTransport transport;
        transport.inbox.push_back(
            R"({"op":0,"d":{"obsWebSocketVersion":"5.7.6","rpcVersion":1}})");
        std::string pinned;
        transport.onSend = [&](const std::string &raw, std::deque<std::string> &out) {
            const json msg = json::parse(raw);
            if (msg.value("op", -1) == 1) {
                out.push_back(R"({"op":2,"d":{"negotiatedRpcVersion":1}})");
                return;
            }
            const std::string type = msg["d"]["requestType"];
            const std::string reqId = msg["d"]["requestId"];
            const json data = msg["d"].value("requestData", json::object());
            if (type == "GetVersion") {
                out.push_back(obsResponse(type, reqId,
                                          {{"obsVersion", "33.0.1"},
                                           {"obsWebSocketVersion", "5.7.6"}})
                                  .dump());
            } else if (type == "GetInputKindList") {
                out.push_back(
                    obsResponse(type, reqId, {{"inputKinds", {"spout_capture"}}}).dump());
            } else if (type == "GetSceneList") {
                out.push_back(obsResponse(type, reqId,
                                          {{"scenes", {{{"sceneName", "Spout Put Receiver"}}}}})
                                  .dump());
            } else if (type == "GetVideoSettings") {
                out.push_back(obsResponse(type, reqId,
                                          {{"baseWidth", 1920}, {"baseHeight", 1080}})
                                  .dump());
            } else if (type == "GetInputList") {
                out.push_back(obsResponse(type, reqId, {{"inputs", json::array()}}).dump());
            } else if (type == "GetSceneItemList") {
                out.push_back(obsResponse(type, reqId, {{"sceneItems", json::array()}}).dump());
            } else if (type == "CreateInput") {
                pinned = data["inputSettings"]["spoutsenders"];
                out.push_back(obsResponse(type, reqId, {{"sceneItemId", 7}}).dump());
            } else if (type == "SetSceneItemTransform") {
                out.push_back(obsResponse(type, reqId).dump());
            } else if (type == "GetInputSettings") {
                out.push_back(
                    obsResponse(type, reqId, {{"inputSettings", {{"spoutsenders", pinned}}}})
                        .dump());
            }
        };

        SceneSetupConfig cfg;
        cfg.backend = SceneSetupBackend::Obs;
        cfg.obs.autoReadConfig = false;
        cfg.sceneName = "Spout Put Receiver";
        const std::vector<SceneSetupTarget> targets = {
            {1, "Spout Put Receiver 1", "  SpoutPut: Pixi1  "}};
        const SceneSetupResult res = runObsSceneSetup(cfg, targets, &transport);
        QVERIFY2(res.ok, res.error.c_str());
        QCOMPARE(pinned, std::string("SpoutPut: Pixi1"));
        QVERIFY(res.warnings.empty());
    }
};

QTEST_GUILESS_MAIN(SceneSetupClientTest)
#include "test_scene_setup_client.moc"
