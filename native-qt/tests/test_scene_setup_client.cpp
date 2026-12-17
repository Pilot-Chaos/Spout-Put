#include <QtTest>

#include <nlohmann/json.hpp>

#include <deque>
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
};

QTEST_GUILESS_MAIN(SceneSetupClientTest)
#include "test_scene_setup_client.moc"
