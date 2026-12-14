#include <tm_kit/transport/rabbitmq/RabbitMQComponent.hpp>
#include <tm_kit/infra/Environments.hpp>
#include <tm_kit/basic/real_time_clock/ClockComponent.hpp>
#include <tm_kit/transport/rabbitmq/RabbitMQImporterExporter.hpp>
#if __has_include(<rabbitmq-c/amqp.h>)
#include <rabbitmq-c/amqp.h>
#else
#include <amqp.h>
#endif
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <vector>
using namespace dev::cd606::tm;
using C = transport::rabbitmq::RabbitMQComponent;
using namespace std::chrono_literals;
static void require(bool condition, char const *message)
{
    if (!condition)
        throw std::runtime_error(message);
}
static std::string body(amqp_bytes_t b)
{
    return std::string(static_cast<char const *>(b.bytes), b.len);
}
static auto loc(std::string const &name)
{
    return transport::ConnectionLocator::parse("127.0.0.1:5672:guest:guest:" + name);
}
struct Controls {
    std::mutex mutex;
    std::condition_variable changed;
    std::string pauseBody;
    bool deliveryPaused = false, releaseDelivery = false;
    bool finalPaused = false, releaseFinal = false;
    std::vector<std::pair<std::string, bool>> rejects;
    std::set<amqp_connection_state_t> destroyed;
    amqp_connection_state_t ackFailed = nullptr;
    std::atomic<int> connections{0}, unexpectedReplies{0};
} control;
static thread_local std::string currentBody;
static thread_local amqp_connection_state_t currentConnection = nullptr;
static void wait(std::function<bool()> predicate, char const *message)
{
    std::unique_lock<std::mutex> lock(control.mutex);
    require(control.changed.wait_for(lock, 5s, predicate), message);
}
extern "C" amqp_connection_state_t __real_amqp_new_connection();
extern "C" amqp_connection_state_t __wrap_amqp_new_connection()
{
    ++control.connections;
    return __real_amqp_new_connection();
}
extern "C" int __real_amqp_destroy_connection(amqp_connection_state_t);
extern "C" int __wrap_amqp_destroy_connection(amqp_connection_state_t connection)
{
    auto status = __real_amqp_destroy_connection(connection);
    std::lock_guard<std::mutex> lock(control.mutex);
    control.destroyed.insert(connection);
    control.changed.notify_all();
    return status;
}
extern "C" amqp_rpc_reply_t __real_amqp_consume_message(amqp_connection_state_t, amqp_envelope_t *, timeval const *, int);
extern "C" amqp_rpc_reply_t __wrap_amqp_consume_message(amqp_connection_state_t connection, amqp_envelope_t *envelope, timeval const *timeout, int flags)
{
    auto result = __real_amqp_consume_message(connection, envelope, timeout, flags);
    if (result.reply_type == AMQP_RESPONSE_NORMAL) {
        currentBody = body(envelope->message.body);
        currentConnection = connection;
        std::unique_lock<std::mutex> lock(control.mutex);
        // Allocators may reuse a connection address from an earlier test.
        control.destroyed.erase(connection);
        if (currentBody == control.pauseBody) {
            control.deliveryPaused = true;
            control.changed.notify_all();
            control.changed.wait(lock, [] { return control.releaseDelivery; });
        }
    }
    return result;
}
extern "C" int __real_amqp_basic_reject(amqp_connection_state_t, amqp_channel_t, uint64_t, amqp_boolean_t);
extern "C" int __wrap_amqp_basic_reject(amqp_connection_state_t connection, amqp_channel_t channel, uint64_t tag, amqp_boolean_t requeue)
{
    {
        std::lock_guard<std::mutex> lock(control.mutex);
        control.rejects.emplace_back(currentBody, requeue);
        control.changed.notify_all();
    }
    return __real_amqp_basic_reject(connection, channel, tag, requeue);
}
extern "C" int __real_amqp_basic_ack(amqp_connection_state_t, amqp_channel_t, uint64_t, amqp_boolean_t);
extern "C" int __wrap_amqp_basic_ack(amqp_connection_state_t connection, amqp_channel_t channel, uint64_t tag, amqp_boolean_t multiple)
{
    if (currentBody == "ack-fail") {
        std::lock_guard<std::mutex> lock(control.mutex);
        control.ackFailed = connection;
        control.changed.notify_all();
        return AMQP_STATUS_SOCKET_ERROR;
    }
    return __real_amqp_basic_ack(connection, channel, tag, multiple);
}
extern "C" int __real_amqp_basic_publish(amqp_connection_state_t, amqp_channel_t, amqp_bytes_t, amqp_bytes_t, amqp_boolean_t, amqp_boolean_t, amqp_basic_properties_t const *, amqp_bytes_t);
extern "C" int __wrap_amqp_basic_publish(
    amqp_connection_state_t connection,
    amqp_channel_t channel,
    amqp_bytes_t exchange,
    amqp_bytes_t key,
    amqp_boolean_t mandatory,
    amqp_boolean_t immediate,
    amqp_basic_properties_t const *properties,
    amqp_bytes_t data)
{
    auto text = body(data);
    if (text == "should-not-publish")
        ++control.unexpectedReplies;
    auto status = __real_amqp_basic_publish(connection, channel, exchange, key, mandatory, immediate, properties, data);
    if (text == "old-final") {
        std::unique_lock<std::mutex> lock(control.mutex);
        control.finalPaused = true;
        control.changed.notify_all();
        control.changed.wait(lock, [] { return control.releaseFinal; });
    }
    return status;
}

static void subscriptionRemoval(std::string const &prefix)
{
    bool entered = false, release = false;
    amqp_connection_state_t consumed = nullptr;
    auto node = std::make_unique<int>(0);
    C consumer, publisher;
    auto number = consumer.rabbitmq_addExchangeSubscriptionClient(loc("amq.topic[durable=true]"), prefix, [&, pointer = node.get()](basic::ByteDataWithTopic &&) {
        {
            std::unique_lock<std::mutex> lock(control.mutex);
            consumed = currentConnection;
            entered = true;
            control.changed.notify_all();
            control.changed.wait(lock, [&] { return release; });
        }
        // Removal must not hold the component lock while waiting for us.
        consumer.rabbitmq_getExchangePublisher(loc("amq.topic"));
        ++*pointer;
    });
    auto publish = publisher.rabbitmq_getExchangePublisher(loc("amq.topic"));
    publish({prefix, "blocking"});
    wait([&] { return entered; }, "subscription callback did not start");
    auto removal = std::async(std::launch::async, [&] { consumer.rabbitmq_removeExchangeSubscriptionClient(number); });
    bool blocked = removal.wait_for(100ms) == std::future_status::timeout;
    {
        std::lock_guard<std::mutex> lock(control.mutex);
        release = true;
        control.changed.notify_all();
    }
    require(removal.wait_for(5s) == std::future_status::ready, "subscription removal deadlocked");
    removal.get();
    require(blocked && *node == 1, "subscription removal returned before callback completion");
    node.reset();
    {
        std::lock_guard<std::mutex> lock(control.mutex);
        require(control.destroyed.count(consumed), "subscription connection outlived removal");
    }
}

static void importerStop(std::string const &prefix)
{
    using Env = infra::Environment<infra::CheckTimeComponent<false>, infra::TrivialExitControlComponent, basic::real_time_clock::ClockComponent, C>;
    using Factory = transport::rabbitmq::RabbitMQImporterExporter<Env>;
    bool entered = false, release = false;
    Env env;
    C publisher;
    transport::WireToUserHook hook{[&](basic::ByteDataView const &view) -> std::optional<basic::ByteData> {
        std::unique_lock<std::mutex> lock(control.mutex);
        entered = true;
        control.changed.notify_all();
        control.changed.wait(lock, [&] { return release; });
        return basic::ByteData{std::string(view.content)};
    }};
    auto exercise = [&](auto importer) {
        entered = false;
        release = false;
        importer->control(&env, "restart", {});
        auto publish = publisher.rabbitmq_getExchangePublisher(loc("amq.topic"));
        publish({prefix, "importer-stop"});
        wait([&] { return entered; }, "importer callback did not start");
        auto stopping = std::async(std::launch::async, [&] { importer->control(&env, "stop", {}); });
        bool blocked = stopping.wait_for(100ms) == std::future_status::timeout;
        {
            std::lock_guard<std::mutex> lock(control.mutex);
            release = true;
            control.changed.notify_all();
        }
        require(stopping.wait_for(5s) == std::future_status::ready, "importer stop deadlocked");
        stopping.get();
        require(blocked, "importer stop detached instead of waiting");
        importer.reset();
        require(env.rabbitmq_threadHandles().empty(), "importer stop left an active subscription");
    };
    exercise(Factory::createImporter(loc("amq.topic[durable=true]"), prefix, hook));
    exercise(Factory::createTypedImporter<std::string>(loc("amq.topic[durable=true]"), prefix, hook));
}

static void rpcRemoval(std::string const &prefix)
{
    bool entered = false, release = false, peerReceived = false;
    std::function<void(bool, basic::ByteDataWithID &&)> reply;
    C server, clients;
    auto queue = loc(prefix + ".rpc");
    reply = server.rabbitmq_setRPCQueueServer(queue, [&](basic::ByteDataWithID &&d) { reply(true, std::move(d)); });
    uint32_t first, second;
    auto request = clients.rabbitmq_setRPCQueueClient(
        queue,
        [&](bool, basic::ByteDataWithID &&) {
            {
                std::unique_lock<std::mutex> lock(control.mutex);
                entered = true;
                control.changed.notify_all();
                control.changed.wait(lock, [&] { return release; });
            }
            clients.rabbitmq_getExchangePublisher(loc("amq.topic"));
        },
        std::nullopt,
        &first);
    auto peer = clients.rabbitmq_setRPCQueueClient(
        queue,
        [&](bool, basic::ByteDataWithID &&) {
            std::lock_guard<std::mutex> lock(control.mutex);
            peerReceived = true;
            control.changed.notify_all();
        },
        std::nullopt,
        &second);
    request({"first", "rpc-blocking"});
    wait([&] { return entered; }, "RPC callback did not start");
    auto removal = std::async(std::launch::async, [&] { clients.rabbitmq_removeRPCQueueClient(queue, first); });
    bool blocked = removal.wait_for(100ms) == std::future_status::timeout;
    {
        std::lock_guard<std::mutex> lock(control.mutex);
        release = true;
        control.changed.notify_all();
    }
    require(removal.wait_for(5s) == std::future_status::ready, "shared RPC removal deadlocked");
    removal.get();
    require(blocked, "shared RPC removal returned before callback completion");
    peer({"peer", "peer"});
    wait([&] { return peerReceived; }, "remaining RPC client stopped working");
    clients.rabbitmq_removeRPCQueueClient(queue, second);
}

static void selfRemoval(std::string const &prefix)
{
    bool done = false, visible = false;
    C subscriber, publisher;
    uint32_t number = subscriber.rabbitmq_addExchangeSubscriptionClient(loc("amq.topic[durable=true]"), prefix, [&](basic::ByteDataWithTopic &&) {
        subscriber.rabbitmq_removeExchangeSubscriptionClient(number);
        visible = !subscriber.rabbitmq_threadHandles().empty();
        std::lock_guard<std::mutex> lock(control.mutex);
        done = true;
        control.changed.notify_all();
    });
    auto publish = publisher.rabbitmq_getExchangePublisher(loc("amq.topic"));
    publish({prefix, "self-remove"});
    wait([&] { return done; }, "self-removal deadlocked");
    require(visible, "self-removing worker disappeared from diagnostics");
}

static void rpcSelfRemoval(std::string const &prefix)
{
    bool done = false, visible = false;
    std::function<void(bool, basic::ByteDataWithID &&)> reply;
    auto queue = loc(prefix + ".rpc");
    C server, client;
    reply = server.rabbitmq_setRPCQueueServer(queue, [&](basic::ByteDataWithID &&data) { reply(true, std::move(data)); });
    uint32_t number;
    auto request = client.rabbitmq_setRPCQueueClient(
        queue,
        [&](bool, basic::ByteDataWithID &&) {
            client.rabbitmq_removeRPCQueueClient(queue, number);
            visible = !client.rabbitmq_threadHandles().empty();
            std::lock_guard<std::mutex> lock(control.mutex);
            done = true;
            control.changed.notify_all();
        },
        std::nullopt,
        &number);
    request({"self", "self-rpc"});
    wait([&] { return done; }, "RPC self-removal deadlocked");
    require(visible, "self-removing RPC worker disappeared from diagnostics");
}

static void settlement(std::string const &prefix)
{
    C subscriber, publisher;
    {
        std::lock_guard<std::mutex> lock(control.mutex);
        control.pauseBody = "stop-race";
        control.deliveryPaused = false;
        control.releaseDelivery = false;
    }
    std::atomic<int> callbacks{0};
    auto number = subscriber.rabbitmq_addExchangeSubscriptionClient(loc("amq.topic[durable=true]"), prefix, [&](basic::ByteDataWithTopic &&) { ++callbacks; });
    auto publish = publisher.rabbitmq_getExchangePublisher(loc("amq.topic"));
    publish({prefix, "stop-race"});
    wait([] { return control.deliveryPaused; }, "consume interlock did not pause");
    auto removal = std::async(std::launch::async, [&] { subscriber.rabbitmq_removeExchangeSubscriptionClient(number); });
    auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!subscriber.rabbitmq_threadHandles().empty() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    require(subscriber.rabbitmq_threadHandles().empty(), "stop did not detach subscription");
    {
        std::lock_guard<std::mutex> lock(control.mutex);
        control.releaseDelivery = true;
        control.changed.notify_all();
    }
    require(removal.wait_for(5s) == std::future_status::ready, "stop-race removal deadlocked");
    removal.get();
    {
        std::lock_guard<std::mutex> lock(control.mutex);
        bool requeued = false;
        for (auto const &r : control.rejects)
            if (r.first == "stop-race")
                requeued = r.second;
        require(requeued && callbacks == 0, "undelivered shutdown message was discarded or delivered");
        control.pauseBody.clear();
    }
    C failing(C::Ignore);
    auto failedNumber = failing.rabbitmq_addExchangeSubscriptionClient(loc("amq.topic[durable=true]"), prefix + ".ack", [](basic::ByteDataWithTopic &&) {});
    publish({prefix + ".ack", "ack-fail"});
    wait([] { return control.ackFailed && control.destroyed.count(control.ackFailed); }, "ACK failure did not close consumer under Ignore policy");
    failing.rabbitmq_removeExchangeSubscriptionClient(failedNumber);
    std::lock_guard<std::mutex> lock(control.mutex);
    for (auto const &r : control.rejects)
        require(r.first != "ack-fail", "failed ACK was followed by reject");
}

static void routes(std::string const &prefix)
{
    bool oldSeen = false, newSeen = false, oldReply = false, newReply = false;
    std::function<void(bool, basic::ByteDataWithID &&)> reply;
    C server, first;
    auto queue = loc(prefix + ".rpc");
    reply = server.rabbitmq_setRPCQueueServer(queue, [&](basic::ByteDataWithID &&d) {
        std::lock_guard<std::mutex> lock(control.mutex);
        if (d.content == "old")
            oldSeen = true;
        else
            newSeen = true;
        control.changed.notify_all();
    });
    auto a = first.rabbitmq_setRPCQueueClient(queue, [&](bool, basic::ByteDataWithID &&d) {
        std::lock_guard<std::mutex> lock(control.mutex);
        oldReply = d.content == "old-final";
        control.changed.notify_all();
    });
    auto b = first.rabbitmq_setRPCQueueClient(queue, [&](bool, basic::ByteDataWithID &&d) {
        std::lock_guard<std::mutex> lock(control.mutex);
        newReply = d.content == "new-final";
        control.changed.notify_all();
    });
    a({"same-id", "old"});
    wait([&] { return oldSeen; }, "old request not received");
    auto final = std::async(std::launch::async, [&] { reply(true, {"same-id", "old-final"}); });
    wait([] { return control.finalPaused; }, "final publish interlock did not pause");
    // Reuse the same reply queue only after the old response arrived. The
    // client's old route is gone, while the server's publish is still paused.
    wait([&] { return oldReply; }, "old reply was not delivered before id reuse");
    b({"same-id", "new"});
    wait([&] { return newSeen; }, "replacement request not registered");
    {
        std::lock_guard<std::mutex> lock(control.mutex);
        control.releaseFinal = true;
        control.changed.notify_all();
    }
    require(final.wait_for(5s) == std::future_status::ready, "final publish interlock deadlocked");
    final.get();
    reply(true, {"same-id", "new-final"});
    wait([&] { return oldReply && newReply; }, "old final erased the newer route");
}

static void failedRoutes(std::string const &prefix)
{
    constexpr int failures = 24;
    int initialRejects;
    {
        std::lock_guard<std::mutex> lock(control.mutex);
        initialRejects = control.rejects.size();
    }
    C server(C::Ignore), client;
    transport::ByteDataHookPair hooks;
    hooks.wireToUser = transport::WireToUserHook{[](basic::ByteDataView const &view) -> std::optional<basic::ByteData> {
        if (view.content == "hook-error")
            throw std::runtime_error("bad hook input");
        if (view.content == "hook-filter")
            return std::nullopt;
        return basic::ByteData{std::string(view.content)};
    }};
    auto reply = server.rabbitmq_setRPCQueueServer(loc(prefix + ".rpc"), [](basic::ByteDataWithID &&) { throw std::runtime_error("bad callback input"); }, hooks);
    auto request = client.rabbitmq_setRPCQueueClient(loc(prefix + ".rpc"), [](bool, basic::ByteDataWithID &&) {});
    for (int i = 0; i < failures; ++i)
        request({std::to_string(i), i % 3 == 0 ? "hook-error" : i % 3 == 1 ? "hook-filter" : "callback-error"});
    wait([&] { return control.rejects.size() >= static_cast<std::size_t>(initialRejects + failures); }, "failed requests were not settled");
    for (int i = 0; i < failures; ++i)
        reply(true, {std::to_string(i), "should-not-publish"});
    require(control.unexpectedReplies == 0, "failed requests retained routable server entries");
    std::lock_guard<std::mutex> lock(control.mutex);
    for (std::size_t i = initialRejects; i < control.rejects.size(); ++i)
        require(!control.rejects[i].second, "poison messages would loop under Ignore");
}

static void connectionCache(std::string const &prefix)
{
    int before = control.connections;
    C component;
    for (int ttl = 0; ttl < 100; ++ttl)
        component.rabbitmq_getExchangePublisher(loc("amq.topic[ttl_ms=" + std::to_string(ttl) + "]"));
    component.rabbitmq_getExchangePublisher(loc("amq.topic[vhost=/]"));
    require(control.connections == before + 1, "TTL/vhost default split publishing connections");
    bool distinctVhost = false;
    try {
        component.rabbitmq_getExchangePublisher(loc("amq.topic[vhost=" + prefix + "]"));
    } catch (transport::rabbitmq::RabbitMQComponentException const &) {
        distinctVhost = true;
    }
    require(distinctVhost && control.connections == before + 2, "different virtual hosts shared a connection");
}
int main(int argc, char **argv)
{
    try {
        require(argc == 2, "unique prefix required");
        std::string prefix = argv[1];
        subscriptionRemoval(prefix + ".sub");
        importerStop(prefix + ".importer");
        rpcRemoval(prefix + ".shared");
        selfRemoval(prefix + ".self");
        rpcSelfRemoval(prefix + ".selfrpc");
        settlement(prefix + ".settle");
        routes(prefix + ".generation");
        failedRoutes(prefix + ".failed");
        connectionCache(prefix);
        std::cout << "PASS review: synchronous/shared/self removal, shutdown requeue, ACK failure, generation routes, 24 failed routes, 100 TTL connection keys\n";
    } catch (std::exception const &exception) {
        std::cerr << "FAIL " << exception.what() << "\n";
        return 1;
    }
}
