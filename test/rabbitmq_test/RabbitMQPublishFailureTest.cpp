#include <tm_kit/transport/rabbitmq/RabbitMQComponent.hpp>
#if __has_include(<rabbitmq-c/amqp.h>)
#include <rabbitmq-c/amqp.h>
#else
#include <amqp.h>
#endif
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <stdexcept>

using namespace dev::cd606::tm;
using Component = transport::rabbitmq::RabbitMQComponent;

// Only the calling test thread injects a local error; all other calls use the
// actual rabbitmq-c transport against the local guest broker.
static thread_local bool failNextPublish = false;
static std::atomic<bool> sawMandatory{false};
extern "C" int __real_amqp_basic_publish(amqp_connection_state_t, amqp_channel_t, amqp_bytes_t, amqp_bytes_t, amqp_boolean_t, amqp_boolean_t, amqp_basic_properties_t const *, amqp_bytes_t);
extern "C" int __wrap_amqp_basic_publish(
    amqp_connection_state_t connection,
    amqp_channel_t channel,
    amqp_bytes_t exchange,
    amqp_bytes_t key,
    amqp_boolean_t mandatory,
    amqp_boolean_t immediate,
    amqp_basic_properties_t const *properties,
    amqp_bytes_t body)
{
    if (mandatory)
        sawMandatory = true;
    if (failNextPublish) {
        failNextPublish = false;
        return AMQP_STATUS_SOCKET_ERROR;
    }
    return __real_amqp_basic_publish(connection, channel, exchange, key, mandatory, immediate, properties, body);
}

static void require(bool condition, char const *message)
{
    if (!condition)
        throw std::runtime_error(message);
}

static void checkFailure(Component::ExceptionPolicy policy, std::function<void()> send)
{
    failNextPublish = true;
    bool threw = false;
    try {
        send();
    } catch (transport::rabbitmq::RabbitMQComponentException const &exception) {
        threw = true;
        require(std::string(exception.what()).find(amqp_error_string2(AMQP_STATUS_SOCKET_ERROR)) != std::string::npos, "publish error did not include the local failure reason");
    }
    require(!failNextPublish, "publish was not attempted");
    require(threw == (policy == Component::Throw), "incorrect write exception policy");
}

static void testPolicy(std::string const &prefix, Component::ExceptionPolicy policy)
{
    auto locator = [](std::string const &name) { return transport::ConnectionLocator::parse("127.0.0.1:5672:guest:guest:" + name); };
    std::mutex mutex;
    std::condition_variable ready;
    bool broadcastReceived = false, requestReceived = false, replyReceived = false;
    bool contentValid = true;
    Component subscriber, publisher(policy), client(policy), server(policy);
    subscriber.rabbitmq_addExchangeSubscriptionClient(locator("amq.topic[durable=true]"), prefix, [&](basic::ByteDataWithTopic &&data) {
        std::lock_guard<std::mutex> lock(mutex);
        contentValid = contentValid && data.content == "broadcast";
        broadcastReceived = true;
        ready.notify_all();
    });
    auto publish = publisher.rabbitmq_getExchangePublisher(locator("amq.topic"));
    checkFailure(policy, [&] { publish({prefix, "broadcast"}); });
    publish({prefix, "broadcast"});

    auto reply = server.rabbitmq_setRPCQueueServer(locator(prefix + ".rpc"), [&](basic::ByteDataWithID &&data) {
        std::lock_guard<std::mutex> lock(mutex);
        contentValid = contentValid && data.id == "request" && data.content == "request-body";
        requestReceived = true;
        ready.notify_all();
    });
    auto request = client.rabbitmq_setRPCQueueClient(locator(prefix + ".rpc"), [&](bool final, basic::ByteDataWithID &&data) {
        std::lock_guard<std::mutex> lock(mutex);
        contentValid = contentValid && final && data.id == "request" && data.content == "reply-body";
        replyReceived = true;
        ready.notify_all();
    });
    checkFailure(policy, [&] { request({"request", "request-body"}); });
    request({"request", "request-body"});
    {
        std::unique_lock<std::mutex> lock(mutex);
        require(ready.wait_for(lock, std::chrono::seconds(5), [&] { return broadcastReceived && requestReceived; }), "successful send after local failure was not delivered");
    }
    checkFailure(policy, [&] { reply(true, {"request", "reply-body"}); });
    reply(true, {"request", "reply-body"});
    {
        std::unique_lock<std::mutex> lock(mutex);
        require(ready.wait_for(lock, std::chrono::seconds(5), [&] { return replyReceived; }), "final reply route was lost after local publish failure");
        require(contentValid, "received content mismatch");
    }
}

int main(int argc, char **argv)
{
    try {
        require(argc == 2, "unique test prefix required");
        for (auto policy : {Component::Throw, Component::IgnoreForWriteAndThrowForRead, Component::IgnoreForWriteAndStopForRead, Component::Ignore}) {
            testPolicy(std::string(argv[1]) + ".p" + std::to_string(static_cast<int>(policy)), policy);
        }
        require(!sawMandatory, "mandatory enabled without a return-frame consumer");
        std::cout << "PASS local publish failure: 4 policies x broadcast/request/reply, subsequent sends delivered\n";
    } catch (std::exception const &exception) {
        std::cerr << "FAIL " << exception.what() << "\n";
        return 1;
    }
}
