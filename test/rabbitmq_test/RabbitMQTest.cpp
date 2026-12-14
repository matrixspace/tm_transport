#include <tm_kit/transport/rabbitmq/RabbitMQComponent.hpp>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <stdexcept>
using namespace dev::cd606::tm;
using C = transport::rabbitmq::RabbitMQComponent;
static void require(bool ok, char const *message)
{
    if (!ok)
        throw std::runtime_error(message);
}
int main(int argc, char **argv)
{
    try {
        std::string prefix = argc > 1 ? argv[1] : "tmkit.test.rabbitmq";
        int count = argc > 2 ? std::stoi(argv[2]) : 100;
        auto locator = [](std::string const &name) { return transport::ConnectionLocator::parse("127.0.0.1:5672:guest:guest:" + name); };
        std::mutex mutex;
        std::condition_variable cv;
        std::atomic<int> broadcasts{0}, replies{0};
        std::function<void(bool, basic::ByteDataWithID &&)> reply;
        std::function<void(basic::ByteDataWithID &&)> request;
        C subscriber, publisher, server, client;
        auto sub = subscriber.rabbitmq_addExchangeSubscriptionClient(locator("amq.topic[durable=true]"), prefix + ".#", [&](basic::ByteDataWithTopic &&d) {
            require(d.content == std::string("a\0b", 3), "broadcast payload corrupt");
            ++broadcasts;
            cv.notify_all();
        });
        auto publish = publisher.rabbitmq_getExchangePublisher(locator("amq.topic"));
        auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < count; ++i)
            publish({prefix + ".value", std::string("a\0b", 3)});
        {
            std::unique_lock<std::mutex> lock(mutex);
            require(cv.wait_for(lock, std::chrono::seconds(10), [&] { return broadcasts == count; }), "broadcast timeout");
        }
        reply = server.rabbitmq_setRPCQueueServer(locator(prefix + ".rpc"), [&](basic::ByteDataWithID &&d) { reply(true, std::move(d)); });
        uint32_t number;
        request = client.rabbitmq_setRPCQueueClient(
            locator(prefix + ".rpc"),
            [&](bool final, basic::ByteDataWithID &&d) {
                require(final && d.content == "hello", "RPC payload or final corrupt");
                ++replies;
                cv.notify_all();
            },
            std::nullopt,
            &number);
        for (int i = 0; i < count; ++i)
            request({std::to_string(i), "hello"});
        {
            std::unique_lock<std::mutex> lock(mutex);
            require(cv.wait_for(lock, std::chrono::seconds(10), [&] { return replies == count; }), "RPC timeout");
        }
        client.rabbitmq_removeRPCQueueClient(locator(prefix + ".rpc"), number);
        bool stopped = false;
        try {
            request({"stopped", "hello"});
        } catch (std::exception const &) {
            stopped = true;
        }
        require(stopped, "stopped requester accepted send");
        subscriber.rabbitmq_removeExchangeSubscriptionClient(sub);
        C missing;
        auto invalid = missing.rabbitmq_setRPCQueueClient(locator(prefix + ".absent"), [](bool, basic::ByteDataWithID &&) {});
        // An absent destination is not a local publish error. No broker
        // confirmation or mandatory-return handling is enabled.
        invalid({"absent", "hello"});
        auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        std::cout << "PASS broadcasts=" << broadcasts << " replies=" << replies << " elapsed=" << seconds << "\n";
    } catch (std::exception const &e) {
        std::cerr << "FAIL " << e.what() << "\n";
        return 1;
    }
}
