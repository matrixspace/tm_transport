#include <tm_kit/transport/rabbitmq/RabbitMQComponent.hpp>
#if __has_include(<rabbitmq-c/amqp.h>)
#include <rabbitmq-c/amqp.h>
#include <rabbitmq-c/tcp_socket.h>
#else
#include <amqp.h>
#include <amqp_tcp_socket.h>
#endif
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>

using namespace dev::cd606::tm;
using Component = transport::rabbitmq::RabbitMQComponent;
static void require(bool condition, char const *message)
{
    if (!condition)
        throw std::runtime_error(message);
}
static std::string bytes(amqp_bytes_t value)
{
    return std::string(static_cast<char const *>(value.bytes), value.len);
}
static auto locator(std::string const &properties = "")
{
    return transport::ConnectionLocator::parse("127.0.0.1:5672:guest:guest:amq.topic" + properties);
}

struct ConnectionDeleter {
    void operator()(amqp_connection_state_t connection) const
    {
        amqp_destroy_connection(connection);
    }
};
struct Message {
    std::string body;
    std::optional<std::string> expiration;
};

// No consumer is registered: messages really remain ready in the broker,
// rather than being prefetched into a slow callback's client-side buffer.
class BrokerQueue {
    std::unique_ptr<amqp_connection_state_t_, ConnectionDeleter> connection_;
    std::string name_;
    void checkRpc()
    {
        require(amqp_get_rpc_reply(connection_.get()).reply_type == AMQP_RESPONSE_NORMAL, "broker RPC failed");
    }

public:
    BrokerQueue(std::string const &topic, bool queueTtl = false)
        : connection_(amqp_new_connection())
    {
        require(connection_ != nullptr, "connection allocation failed");
        auto socket = amqp_tcp_socket_new(connection_.get());
        require(socket && amqp_socket_open(socket, "127.0.0.1", 5672) == AMQP_STATUS_OK, "cannot connect to local broker");
        require(amqp_login(connection_.get(), "/", 0, 131072, 0, AMQP_SASL_METHOD_PLAIN, "guest", "guest").reply_type == AMQP_RESPONSE_NORMAL, "login failed");
        amqp_channel_open(connection_.get(), 1);
        checkRpc();
        amqp_table_entry_t entry{};
        entry.key = amqp_cstring_bytes("x-message-ttl");
        entry.value.kind = AMQP_FIELD_KIND_I32;
        entry.value.value.i32 = 1000;
        amqp_table_t arguments{1, &entry};
        auto queue = amqp_queue_declare(connection_.get(), 1, amqp_empty_bytes, false, false, true, true, queueTtl ? arguments : amqp_empty_table);
        checkRpc();
        name_ = bytes(queue->queue);
        amqp_queue_bind(connection_.get(), 1, amqp_cstring_bytes(name_.c_str()), amqp_cstring_bytes("amq.topic"), amqp_cstring_bytes(topic.c_str()), amqp_empty_table);
        checkRpc();
    }
    void waitReady(uint32_t expected)
    {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(800);
        do {
            auto queue = amqp_queue_declare(connection_.get(), 1, amqp_cstring_bytes(name_.c_str()), true, false, true, true, amqp_empty_table);
            checkRpc();
            if (queue->message_count == expected && queue->consumer_count == 0)
                return;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        } while (std::chrono::steady_clock::now() < deadline);
        throw std::runtime_error("messages were not ready in the consumer-free broker queue");
    }
    std::optional<Message> get()
    {
        amqp_maybe_release_buffers(connection_.get());
        auto reply = amqp_basic_get(connection_.get(), 1, amqp_cstring_bytes(name_.c_str()), true);
        require(reply.reply_type == AMQP_RESPONSE_NORMAL, "basic.get failed");
        if (reply.reply.id == AMQP_BASIC_GET_EMPTY_METHOD)
            return std::nullopt;
        require(reply.reply.id == AMQP_BASIC_GET_OK_METHOD, "unexpected basic.get method");
        amqp_message_t message{};
        require(amqp_read_message(connection_.get(), 1, &message, 0).reply_type == AMQP_RESPONSE_NORMAL, "body read failed");
        auto guard = std::unique_ptr<amqp_message_t, decltype(&amqp_destroy_message)>(&message, amqp_destroy_message);
        Message result{bytes(message.body), std::nullopt};
        if (message.properties._flags & AMQP_BASIC_EXPIRATION_FLAG)
            result.expiration = bytes(message.properties.expiration);
        return result;
    }
};

static void invalidConfigurations()
{
    Component component;
    for (auto value : {"", "-1", "+1", "1.5", "1ms", "1 0", "315360000001", "18446744073709551616"}) {
        bool rejected = false;
        try {
            component.rabbitmq_getExchangePublisher(locator(std::string("[ttl_ms=") + value + "]"));
        } catch (transport::rabbitmq::RabbitMQComponentException const &exception) {
            rejected = std::string(exception.what()).find("ttl_ms") != std::string::npos;
        }
        require(rejected, "invalid ttl_ms was not rejected as a configuration error");
    }
}

int main(int argc, char **argv)
{
    try {
        require(argc == 2, "unique topic required");
        invalidConfigurations();
        std::string topic = argv[1];
        std::mutex mutex;
        std::condition_variable ready;
        int fastReceived = 0;
        Component fast, publisher;
        BrokerQueue slow(topic), anotherSlow(topic), queuePolicy(topic, true);
        fast.rabbitmq_addExchangeSubscriptionClient(locator("[durable=true]"), topic, [&](basic::ByteDataWithTopic &&) {
            std::lock_guard<std::mutex> lock(mutex);
            ++fastReceived;
            ready.notify_all();
        });
        auto send = [&](std::string const &properties, std::string const &body) {
            auto publish = publisher.rabbitmq_getExchangePublisher(locator(properties));
            publish({topic, body});
        };
        send("", "default");
        send("[ttl_ms=0]", "zero");
        send("[ttl_ms=1000]", "short");
        send("[ttl_ms=5000]", "long");
        send("[ttl_ms=315360000000]", "maximum");
        auto hooked = publisher.rabbitmq_getExchangePublisher(locator("[ttl_ms=0005000]"), transport::UserToWireHook{[](basic::ByteData &&data) { return basic::ByteData{"hook-" + data.content}; }});
        hooked({topic, "long"});
        slow.waitReady(6);
        anotherSlow.waitReady(6);
        queuePolicy.waitReady(6);
        {
            std::unique_lock<std::mutex> lock(mutex);
            require(ready.wait_for(lock, std::chrono::seconds(3), [&] { return fastReceived == 6; }), "fast subscriber missed a message");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2200));
        std::map<std::string, std::optional<std::string>> expected{{"default", std::nullopt}, {"zero", std::nullopt}, {"long", "5000"}, {"maximum", "315360000000"}, {"hook-long", "5000"}};
        for (auto queue : {&slow, &anotherSlow}) {
            auto remaining = expected;
            while (auto message = queue->get()) {
                auto found = remaining.find(message->body);
                require(found != remaining.end(), "expired, duplicate or unexpected message delivered");
                require(found->second == message->expiration, "expiration header mismatch");
                remaining.erase(found);
            }
            require(remaining.empty(), "unexpired message lost while waiting in the broker");
        }
        require(!queuePolicy.get(), "publisher disabled the broker queue TTL");
        std::cout << "PASS TTL: default/zero retained after 2.2s; explicit expiration, two slow queues, fast subscriber, hook, boundary and queue-TTL checks\n";
    } catch (std::exception const &exception) {
        std::cerr << "FAIL " << exception.what() << "\n";
        return 1;
    }
}
