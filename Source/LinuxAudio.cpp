#include "AudioBackend.h"
#include "Protocol.h"

#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QString>

#include <pipewire/extensions/metadata.h>
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/pod/builder.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <unistd.h>
#include <vector>

// <editor-fold desc="PipeWire session">
namespace
{
    using HIAudioStreamer::Channels;

    constexpr auto Rate = 48000;
    constexpr auto FrameBytes = static_cast<std::uint32_t>(sizeof(float) * Channels);
    constexpr auto RoundtripSeconds = 2;
    // Our own nodes start with this, so the capture and the mute can tell them from everyone
    // else's: a node's process id is not among the properties PipeWire hands every client.
    constexpr auto OwnPrefix = "HIAudioStreamer";
    constexpr auto RenderName = "HIAudioStreamer";
    constexpr auto CaptureName = "HIAudioStreamer.Capture";
    constexpr auto MuteSinkName = "HIAudioStreamer.Mute";
    constexpr auto OutputStreamClass = "Stream/Output/Audio";
    constexpr auto SinkClass = "Audio/Sink";
    constexpr auto SourceClass = "Audio/Source";
    constexpr auto DefaultMetadataName = "default";
    constexpr auto DefaultSinkKey = "default.audio.sink";
    constexpr auto TargetKey = "target.object";

    struct NodeEntry
    {
        QString Name;
        QString Description;
        QString MediaClass;
        int ProcessId = 0;
    };

    struct PortEntry
    {
        std::uint32_t NodeId = SPA_ID_INVALID;
        bool Output = false;
        QString Channel;
    };

    QString Lookup(const spa_dict* props, const char* key)
    {
        const auto* value = props != nullptr ? spa_dict_lookup(props, key) : nullptr;
        return value != nullptr ? QString::fromUtf8(value) : QString();
    }

    class Lock
    {
    public:
        explicit Lock(pw_thread_loop* loop)
            : Loop(loop)
        {
            pw_thread_loop_lock(Loop);
        }
        ~Lock() { pw_thread_loop_unlock(Loop); }

        pw_thread_loop* Loop;
    };

    // One connection to PipeWire with its own loop thread, and the graph as the registry
    // describes it: nodes, ports and the default metadata. Changed runs on the loop thread
    // after every addition or removal, which is where the capture links and the mute moves.
    class Session
    {
    public:
        Session()
        {
            static auto initialised = std::once_flag();
            std::call_once(initialised, [] { pw_init(nullptr, nullptr); });
            Loop = pw_thread_loop_new("HIAudioStreamer", nullptr);
            Context = Loop != nullptr
                ? pw_context_new(pw_thread_loop_get_loop(Loop), nullptr, 0)
                : nullptr;
            if (Context != nullptr && pw_thread_loop_start(Loop) == 0)
            {
                const auto lock = Lock(Loop);
                if (Core = pw_context_connect(Context, nullptr, 0); Core != nullptr)
                {
                    Registry = pw_core_get_registry(Core, PW_VERSION_REGISTRY, 0);
                    pw_registry_add_listener(Registry, &RegistryHook, &RegistryEvents, this);
                    Roundtrip();
                    Roundtrip();
                }
                else Failure = QStringLiteral("Could not connect to PipeWire: %1")
                                   .arg(QString::fromUtf8(std::strerror(errno)));
            }
            else Failure = QStringLiteral("Could not start a PipeWire loop");
        }

        ~Session()
        {
            if (Loop != nullptr)
            {
                {
                    const auto lock = Lock(Loop);
                    if (Metadata != nullptr)
                        pw_proxy_destroy(reinterpret_cast<pw_proxy*>(Metadata));
                    if (Registry != nullptr)
                        pw_proxy_destroy(reinterpret_cast<pw_proxy*>(Registry));
                }
                pw_thread_loop_stop(Loop);
                if (Core != nullptr) pw_core_disconnect(Core);
                if (Context != nullptr) pw_context_destroy(Context);
                pw_thread_loop_destroy(Loop);
            }
        }

        Session(const Session&) = delete;
        Session& operator=(const Session&) = delete;

        [[nodiscard]] bool Connected() const { return Core != nullptr; }

        // With the loop locked: waits until the server has handled everything sent so far,
        // and the events that answer it have arrived.
        void Roundtrip()
        {
            auto state = RoundtripState{this, 0, false};
            auto hook = spa_hook();
            pw_core_add_listener(Core, &hook, &CoreEvents, &state);
            state.Sequence = pw_core_sync(Core, PW_ID_CORE, 0);
            while (!state.Done && pw_thread_loop_timed_wait(Loop, RoundtripSeconds) == 0) {}
            spa_hook_remove(&hook);
        }

        [[nodiscard]] bool IsForeignOutputStream(std::uint32_t nodeId) const
        {
            const auto found = Nodes.find(nodeId);
            return found != Nodes.end() && found->second.MediaClass == OutputStreamClass
                && !found->second.Name.startsWith(OwnPrefix)
                && found->second.ProcessId != getpid();
        }

        [[nodiscard]] QString DefaultSinkName() const
        {
            const auto found = Defaults.find(DefaultSinkKey);
            return found != Defaults.end()
                ? QJsonDocument::fromJson(found->second.toUtf8()).object()["name"].toString()
                : QString();
        }

        pw_thread_loop* Loop = nullptr;
        pw_context* Context = nullptr;
        pw_core* Core = nullptr;
        pw_registry* Registry = nullptr;
        pw_metadata* Metadata = nullptr;
        std::map<std::uint32_t, NodeEntry> Nodes;
        std::map<std::uint32_t, PortEntry> Ports;
        std::map<QString, QString> Defaults;
        std::map<std::uint32_t, QString> Targets;
        std::function<void()> Changed;
        std::function<void(std::uint32_t)> Removed;
        QString Failure;

    private:
        struct RoundtripState
        {
            Session* Owner;
            int Sequence;
            bool Done;
        };

        static void HandleGlobal(void* data, std::uint32_t id, std::uint32_t, const char* type,
                                 std::uint32_t, const spa_dict* props)
        {
            auto* self = static_cast<Session*>(data);
            if (std::strcmp(type, PW_TYPE_INTERFACE_Node) == 0)
            {
                self->Nodes[id] = {Lookup(props, PW_KEY_NODE_NAME),
                                   Lookup(props, PW_KEY_NODE_DESCRIPTION),
                                   Lookup(props, PW_KEY_MEDIA_CLASS),
                                   Lookup(props, PW_KEY_APP_PROCESS_ID).toInt()};
            }
            else if (std::strcmp(type, PW_TYPE_INTERFACE_Port) == 0)
            {
                self->Ports[id] = {Lookup(props, PW_KEY_NODE_ID).toUInt(),
                                   Lookup(props, PW_KEY_PORT_DIRECTION) == "out",
                                   Lookup(props, PW_KEY_AUDIO_CHANNEL)};
            }
            else if (std::strcmp(type, PW_TYPE_INTERFACE_Metadata) == 0
                     && Lookup(props, PW_KEY_METADATA_NAME) == DefaultMetadataName
                     && self->Metadata == nullptr)
            {
                self->Metadata = static_cast<pw_metadata*>(pw_registry_bind(
                    self->Registry, id, PW_TYPE_INTERFACE_Metadata, PW_VERSION_METADATA, 0));
                pw_metadata_add_listener(self->Metadata, &self->MetadataHook, &MetadataEvents,
                                         self);
            }
            if (self->Changed) self->Changed();
        }

        static void HandleGlobalRemove(void* data, std::uint32_t id)
        {
            auto* self = static_cast<Session*>(data);
            self->Nodes.erase(id);
            self->Ports.erase(id);
            self->Targets.erase(id);
            if (self->Removed) self->Removed(id);
        }

        static int HandleProperty(void* data, std::uint32_t subject, const char* key, const char*,
                                  const char* value)
        {
            auto* self = static_cast<Session*>(data);
            if (key == nullptr)
            {
                self->Targets.erase(subject);
                if (subject == PW_ID_CORE) self->Defaults.clear();
            }
            else if (subject == PW_ID_CORE)
            {
                if (value != nullptr) self->Defaults[key] = QString::fromUtf8(value);
                else self->Defaults.erase(key);
            }
            else if (std::strcmp(key, TargetKey) == 0)
            {
                if (value != nullptr) self->Targets[subject] = QString::fromUtf8(value);
                else self->Targets.erase(subject);
            }
            return 0;
        }

        static void HandleDone(void* data, std::uint32_t id, int sequence)
        {
            if (auto* state = static_cast<RoundtripState*>(data);
                id == PW_ID_CORE && sequence == state->Sequence)
            {
                state->Done = true;
                pw_thread_loop_signal(state->Owner->Loop, false);
            }
        }

        static constexpr auto RegistryEvents = pw_registry_events{
            .version = PW_VERSION_REGISTRY_EVENTS,
            .global = HandleGlobal,
            .global_remove = HandleGlobalRemove,
        };
        static constexpr auto MetadataEvents = pw_metadata_events{
            .version = PW_VERSION_METADATA_EVENTS,
            .property = HandleProperty,
        };
        static constexpr auto CoreEvents = pw_core_events{
            .version = PW_VERSION_CORE_EVENTS,
            .done = HandleDone,
        };

        spa_hook RegistryHook{};
        spa_hook MetadataHook{};
    };

    // Interleaved float stereo at Rate; PipeWire's adapter converts to and from the device.
    const spa_pod* StereoFormat(spa_pod_builder& builder)
    {
        auto info = spa_audio_info_raw();
        info.format = SPA_AUDIO_FORMAT_F32;
        info.rate = Rate;
        info.channels = Channels;
        info.position[0] = SPA_AUDIO_CHANNEL_FL;
        info.position[1] = SPA_AUDIO_CHANNEL_FR;
        return spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &info);
    }
} // namespace
// </editor-fold>

// <editor-fold desc="Streams">
namespace
{
    class PipeWireStream final : public HIAudioStreamer::AudioStream
    {
    public:
        PipeWireStream(HIAudioStreamer::CaptureCallback capture,
                       HIAudioStreamer::RenderCallback render)
            : Capture(std::move(capture)), Render(std::move(render))
        {
            if (!Pipe.Connected()) SetFailure(Pipe.Failure);
        }

        ~PipeWireStream() override
        {
            if (Pipe.Connected())
            {
                const auto lock = Lock(Pipe.Loop);
                Pipe.Changed = nullptr;
                Pipe.Removed = nullptr;
                for (auto& [port, links] : Links)
                    for (auto* link : links) pw_proxy_destroy(link);
                if (Stream != nullptr) pw_stream_destroy(Stream);
            }
        }

        [[nodiscard]] QString Error() const override
        {
            const auto guard = std::lock_guard(FailureMutex);
            return Failure;
        }

        // target: a node name to connect to, empty for the default; linkOthers: link every
        // other process's output stream into this one instead of letting the session manager
        // connect it.
        void Start(pw_direction direction, const QString& name, const QString& target,
                   bool linkOthers)
        {
            const auto lock = Lock(Pipe.Loop);
            auto* props = pw_properties_new(
                PW_KEY_MEDIA_TYPE, "Audio",
                PW_KEY_MEDIA_CATEGORY, direction == PW_DIRECTION_OUTPUT ? "Playback" : "Capture",
                PW_KEY_MEDIA_ROLE, "Music",
                PW_KEY_NODE_NAME, name.toUtf8().constData(),
                PW_KEY_APP_NAME, OwnPrefix,
                nullptr);
            if (!target.isEmpty())
                pw_properties_set(props, PW_KEY_TARGET_OBJECT, target.toUtf8().constData());
            Stream = pw_stream_new(Pipe.Core, name.toUtf8().constData(), props);
            pw_stream_add_listener(Stream, &StreamHook, &StreamEvents, this);
            std::uint8_t buffer[1024];
            auto builder = spa_pod_builder();
            spa_pod_builder_init(&builder, buffer, sizeof(buffer));
            const spa_pod* params[] = {StereoFormat(builder)};
            auto flags = static_cast<pw_stream_flags>(PW_STREAM_FLAG_MAP_BUFFERS
                                                      | PW_STREAM_FLAG_RT_PROCESS);
            if (!linkOthers)
                flags = static_cast<pw_stream_flags>(flags | PW_STREAM_FLAG_AUTOCONNECT);
            if (const auto result =
                    pw_stream_connect(Stream, direction, PW_ID_ANY, flags, params, 1);
                result < 0)
            {
                SetFailure(QStringLiteral("Could not connect the PipeWire stream %1: %2")
                               .arg(name, QString::fromUtf8(std::strerror(-result))));
            }
            else if (linkOthers)
            {
                Pipe.Changed = [this] { LinkOthers(); };
                Pipe.Removed = [this](std::uint32_t id) { Unlink(id); };
                Pipe.Roundtrip();
                LinkOthers();
            }
        }

    private:
        void SetFailure(const QString& failure)
        {
            const auto guard = std::lock_guard(FailureMutex);
            Failure = failure;
        }

        // On the loop thread. Left channels go to our left, right to our right, centre and mono
        // to both; LFE is left out, as a stereo downmix does.
        void LinkOthers()
        {
            const auto ownNode = Stream != nullptr ? pw_stream_get_node_id(Stream) : SPA_ID_INVALID;
            auto left = SPA_ID_INVALID;
            auto right = SPA_ID_INVALID;
            for (const auto& [id, port] : Pipe.Ports)
                if (port.NodeId == ownNode && !port.Output)
                {
                    if (port.Channel == "FL") left = id;
                    else if (port.Channel == "FR") right = id;
                }
            if (left != SPA_ID_INVALID && right != SPA_ID_INVALID)
                for (const auto& [id, port] : Pipe.Ports)
                    if (port.Output && !Links.contains(id)
                        && Pipe.IsForeignOutputStream(port.NodeId))
                    {
                        auto& links = Links[id];
                        const auto channel = port.Channel;
                        const auto toLeft = channel.endsWith('L') || channel == "MONO"
                            || channel == "FC";
                        const auto toRight = channel.endsWith('R') || channel == "MONO"
                            || channel == "FC";
                        if (toLeft) links.push_back(CreateLink(port.NodeId, id, ownNode, left));
                        if (toRight) links.push_back(CreateLink(port.NodeId, id, ownNode, right));
                    }
        }

        pw_proxy* CreateLink(std::uint32_t outputNode, std::uint32_t outputPort,
                             std::uint32_t inputNode, std::uint32_t inputPort) const
        {
            auto* props = pw_properties_new(PW_KEY_OBJECT_LINGER, "false", nullptr);
            pw_properties_setf(props, PW_KEY_LINK_OUTPUT_NODE, "%u", outputNode);
            pw_properties_setf(props, PW_KEY_LINK_OUTPUT_PORT, "%u", outputPort);
            pw_properties_setf(props, PW_KEY_LINK_INPUT_NODE, "%u", inputNode);
            pw_properties_setf(props, PW_KEY_LINK_INPUT_PORT, "%u", inputPort);
            auto* link = static_cast<pw_proxy*>(pw_core_create_object(
                Pipe.Core, "link-factory", PW_TYPE_INTERFACE_Link, PW_VERSION_LINK, &props->dict,
                0));
            pw_properties_free(props);
            return link;
        }

        void Unlink(std::uint32_t port)
        {
            if (const auto found = Links.find(port); found != Links.end())
            {
                for (auto* link : found->second) pw_proxy_destroy(link);
                Links.erase(found);
            }
        }

        static void HandleProcess(void* data)
        {
            auto* self = static_cast<PipeWireStream*>(data);
            if (auto* buffer = pw_stream_dequeue_buffer(self->Stream); buffer != nullptr)
            {
                if (auto& block = buffer->buffer->datas[0]; block.data != nullptr)
                {
                    auto* bytes = static_cast<std::uint8_t*>(block.data);
                    if (self->Capture)
                    {
                        const auto offset = std::min(block.chunk->offset, block.maxsize);
                        const auto size = std::min(block.chunk->size, block.maxsize - offset);
                        self->Capture(reinterpret_cast<const float*>(bytes + offset),
                                      size / FrameBytes, Rate);
                    }
                    else
                    {
                        auto frames = block.maxsize / FrameBytes;
                        if (buffer->requested > 0)
                            frames = std::min<std::uint32_t>(frames, buffer->requested);
                        auto* samples = reinterpret_cast<float*>(bytes);
                        std::fill_n(samples, frames * Channels, 0.0f);
                        self->Render(samples, frames, Rate);
                        block.chunk->offset = 0;
                        block.chunk->stride = FrameBytes;
                        block.chunk->size = frames * FrameBytes;
                    }
                }
                pw_stream_queue_buffer(self->Stream, buffer);
            }
        }

        static void HandleStateChanged(void* data, pw_stream_state, pw_stream_state state,
                                       const char* error)
        {
            if (state == PW_STREAM_STATE_ERROR)
            {
                static_cast<PipeWireStream*>(data)->SetFailure(
                    QStringLiteral("PipeWire stopped the stream: %1")
                        .arg(QString::fromUtf8(error != nullptr ? error : "no reason given")));
            }
        }

        static constexpr auto StreamEvents = pw_stream_events{
            .version = PW_VERSION_STREAM_EVENTS,
            .state_changed = HandleStateChanged,
            .process = HandleProcess,
        };

        Session Pipe;
        HIAudioStreamer::CaptureCallback Capture;
        HIAudioStreamer::RenderCallback Render;
        pw_stream* Stream = nullptr;
        spa_hook StreamHook{};
        std::map<std::uint32_t, std::vector<pw_proxy*>> Links;
        mutable std::mutex FailureMutex;
        QString Failure;
    };

    std::unique_ptr<HIAudioStreamer::AudioStream> StartStream(
        pw_direction direction, const QString& name, const QString& target, bool linkOthers,
        HIAudioStreamer::CaptureCallback capture, HIAudioStreamer::RenderCallback render)
    {
        auto stream = std::make_unique<PipeWireStream>(std::move(capture), std::move(render));
        if (stream->Error().isEmpty()) stream->Start(direction, name, target, linkOthers);
        return stream;
    }

    QList<HIAudioStreamer::DeviceInfo> Devices(const char* mediaClass)
    {
        auto devices = QList<HIAudioStreamer::DeviceInfo>();
        auto pipe = Session();
        if (pipe.Connected())
        {
            const auto lock = Lock(pipe.Loop);
            for (const auto& [id, node] : pipe.Nodes)
                if (node.MediaClass == mediaClass && !node.Name.startsWith(OwnPrefix))
                {
                    devices.append({node.Name,
                                    node.Description.isEmpty() ? node.Name : node.Description});
                }
        }
        if (devices.isEmpty()) qWarning("No PipeWire nodes of class %s found", mediaClass);
        return devices;
    }
} // namespace

std::unique_ptr<HIAudioStreamer::AudioStream> HIAudioStreamer::StartSystemCapture(
    CaptureCallback callback)
{
    return StartStream(PW_DIRECTION_INPUT, CaptureName, QString(), true, std::move(callback),
                       nullptr);
}

std::unique_ptr<HIAudioStreamer::AudioStream> HIAudioStreamer::StartDeviceCapture(
    const QString& deviceId, CaptureCallback callback)
{
    return StartStream(PW_DIRECTION_INPUT, CaptureName, deviceId, false, std::move(callback),
                       nullptr);
}

std::unique_ptr<HIAudioStreamer::AudioStream> HIAudioStreamer::StartRender(const QString& deviceId,
                                                                           RenderCallback callback)
{
    return StartStream(PW_DIRECTION_OUTPUT, RenderName, deviceId, false, nullptr,
                       std::move(callback));
}

QList<HIAudioStreamer::DeviceInfo> HIAudioStreamer::InputDevices()
{
    return Devices(SourceClass);
}

QList<HIAudioStreamer::DeviceInfo> HIAudioStreamer::OutputDevices()
{
    return Devices(SinkClass);
}

QString HIAudioStreamer::DefaultOutputId()
{
    auto name = QString();
    if (auto pipe = Session(); pipe.Connected())
    {
        const auto lock = Lock(pipe.Loop);
        name = pipe.DefaultSinkName();
    }
    return name;
}
// </editor-fold>

// <editor-fold desc="Local mute">
namespace
{
    // Every other process's output stream is moved onto a sink of ours that plays nowhere:
    // the capture's links tap the streams themselves, so it still hears them, and our own
    // playback stays where it was. The sink dies with the process; the streams' targets
    // name it and are cleared here or by RestoreLocalOutput.
    class SinkMute final : public HIAudioStreamer::LocalMute
    {
    public:
        SinkMute()
        {
            if (Pipe.Connected())
            {
                const auto lock = Lock(Pipe.Loop);
                auto* props = pw_properties_new(
                    "factory.name", "support.null-audio-sink",
                    PW_KEY_NODE_NAME, MuteSinkName,
                    PW_KEY_NODE_DESCRIPTION, "HIAudioStreamer mute",
                    PW_KEY_MEDIA_CLASS, SinkClass,
                    "audio.position", "FL,FR",
                    PW_KEY_OBJECT_LINGER, "false",
                    nullptr);
                Sink = static_cast<pw_proxy*>(pw_core_create_object(
                    Pipe.Core, "adapter", PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, &props->dict,
                    0));
                pw_properties_free(props);
                Pipe.Roundtrip();
                if (Pipe.Metadata != nullptr)
                {
                    Pipe.Changed = [this] { MoveOthers(); };
                    MoveOthers();
                    Pipe.Roundtrip();
                }
                else Failure = QStringLiteral("PipeWire has no default metadata to move streams");
            }
            else Failure = Pipe.Failure;
        }

        ~SinkMute() override
        {
            if (Pipe.Connected())
            {
                const auto lock = Lock(Pipe.Loop);
                Pipe.Changed = nullptr;
                if (Pipe.Metadata != nullptr)
                    for (const auto node : Moved)
                        pw_metadata_set_property(Pipe.Metadata, node, TargetKey, nullptr, nullptr);
                if (Sink != nullptr) pw_proxy_destroy(Sink);
                Pipe.Roundtrip();
            }
        }

        [[nodiscard]] QString Error() const override { return Failure; }

    private:
        void MoveOthers()
        {
            for (const auto& [id, node] : Pipe.Nodes)
                if (!Moved.contains(id) && Pipe.IsForeignOutputStream(id))
                {
                    pw_metadata_set_property(Pipe.Metadata, id, TargetKey, nullptr, MuteSinkName);
                    Moved.insert(id);
                }
        }

        Session Pipe;
        pw_proxy* Sink = nullptr;
        std::set<std::uint32_t> Moved;
        QString Failure;
    };
} // namespace

std::unique_ptr<HIAudioStreamer::LocalMute> HIAudioStreamer::MuteLocalOutput()
{
    return std::make_unique<SinkMute>();
}

void HIAudioStreamer::RestoreLocalOutput()
{
    if (auto pipe = Session(); pipe.Connected())
    {
        const auto lock = Lock(pipe.Loop);
        if (pipe.Metadata != nullptr)
        {
            for (const auto& [node, target] : pipe.Targets)
                if (target == MuteSinkName)
                    pw_metadata_set_property(pipe.Metadata, node, TargetKey, nullptr, nullptr);
            pipe.Roundtrip();
        }
    }
}
// </editor-fold>