#include <tm_kit/transport/rabbitmq/RabbitMQComponent.hpp>
#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <iostream>
#include <mutex>
#include <thread>
#include <vector>
using namespace dev::cd606::tm;
using Component = transport::rabbitmq::RabbitMQComponent;
using Clock = std::chrono::steady_clock;
static uint64_t nanos()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}
struct Header {
    uint64_t producer, sequence, time, magic;
};
constexpr uint64_t PayloadMagic = 0x1234abcd87654321ULL;
constexpr std::size_t LatencySampleInterval = 64;
constexpr std::size_t MaxLatencySamples = 65536;

struct BenchmarkConfig {
    bool rpc;
    std::string prefix;
    int duration, bytes, threads, peers, window, rate;

    static BenchmarkConfig parse(char **argv)
    {
        BenchmarkConfig config{std::string(argv[1]) == "rpc", argv[2], std::stoi(argv[3]), std::stoi(argv[4]), std::stoi(argv[5]), std::stoi(argv[6]), std::stoi(argv[7]), std::stoi(argv[8])};
        if (config.duration < 1 || config.bytes < 32 || config.threads < 1 || config.peers < 1 || config.window < 1 || config.rate < 0) {
            throw std::runtime_error("invalid benchmark arguments");
        }
        return config;
    }
};

static std::string requestId(Header const &header)
{
    return std::to_string(header.producer) + "." + std::to_string(header.sequence);
}

static std::string makePayload(Header const &header, int bytes)
{
    std::string content(bytes, '\0');
    std::memcpy(content.data(), &header, sizeof(header));
    for (int i = sizeof(header); i < bytes; ++i) {
        content[i] = static_cast<char>((header.sequence + i) % 251);
    }
    return content;
}

static bool validatePayload(basic::ByteDataWithID const &data, bool final, BenchmarkConfig const &config, Header &header)
{
    if (data.content.size() != static_cast<std::size_t>(config.bytes))
        return false;
    std::memcpy(&header, data.content.data(), sizeof(header));
    if (header.producer >= static_cast<uint64_t>(config.threads) || header.magic != PayloadMagic || !final)
        return false;
    if (config.rpc && data.id != requestId(header))
        return false;
    for (std::size_t i = sizeof(header); i < data.content.size(); ++i) {
        if (static_cast<unsigned char>(data.content[i]) != static_cast<unsigned char>((header.sequence + i) % 251))
            return false;
    }
    return true;
}

// Accessed under the benchmark mutex. Bounded recent samples keep the soak's
// measurement overhead independent of the total number of delivered messages.
class LatencySamples {
    uint64_t deliveryCount_ = 0;
    std::vector<double> samples_;

public:
    void record(uint64_t sendTime)
    {
        if ((deliveryCount_++ % LatencySampleInterval) != 0)
            return;
        double microseconds = (nanos() - sendTime) / 1000.0;
        if (samples_.size() < MaxLatencySamples)
            samples_.push_back(microseconds);
        else
            samples_[(deliveryCount_ / LatencySampleInterval) % samples_.size()] = microseconds;
    }
    void sort()
    {
        std::sort(samples_.begin(), samples_.end());
    }
    std::size_t size() const
    {
        return samples_.size();
    }
    double percentile(double fraction) const
    {
        return samples_.empty() ? 0 : samples_[static_cast<std::size_t>((samples_.size() - 1) * fraction)];
    }
};

int main(int argc, char **argv)
{
    if (argc != 9 && argc != 10) {
        std::cerr << "mode prefix seconds bytes threads peers window rate [settle_seconds]\n";
        return 2;
    }
    try {
        int settleSeconds = argc == 10 ? std::stoi(argv[9]) : 6;
        if (settleSeconds < 1)
            throw std::runtime_error("invalid settle_seconds");
        auto config = BenchmarkConfig::parse(argv);
        auto const &[rpc, prefix, duration, bytes, threads, peers, window, rate] = config;
        auto loc = [](std::string const &s) { return transport::ConnectionLocator::parse("127.0.0.1:5672:guest:guest:" + s); };
        std::mutex mutex;
        std::condition_variable cv;
        uint64_t sent = 0, received = 0, errors = 0, duplicates = 0, gaps = 0;
        bool failed = false;
        std::string failure;
        std::vector<std::vector<uint64_t>> next(peers, std::vector<uint64_t>(threads));
        LatencySamples latencies;
        auto receive = [&](int peer, bool final, basic::ByteDataWithID &&data) {
            std::lock_guard<std::mutex> lock(mutex);
            Header h{};
            bool good = validatePayload(data, final, config, h);
            if (!good)
                ++errors;
            else {
                // RPC clients shard producers; broadcast subscribers each see every producer.
                auto &expected = next[rpc ? 0 : peer][h.producer];
                if (h.sequence < expected)
                    ++duplicates;
                if (h.sequence > expected)
                    gaps += h.sequence - expected;
                expected = std::max(expected, h.sequence + 1);
                latencies.record(h.time);
            }
            ++received;
            cv.notify_all();
        };
        // Components die before captured callback state. Both connections exist before producers start.
        std::vector<std::function<void(basic::ByteDataWithID &&)>> requesters;
        std::function<void(bool, basic::ByteDataWithID &&)> replier;
        Component receivers, senders, server;
        if (rpc) {
            replier = server.rabbitmq_setRPCQueueServer(loc(prefix + ".rpc"), [&](basic::ByteDataWithID &&d) { replier(true, std::move(d)); });
            for (int p = 0; p < peers; ++p)
                requesters.push_back(receivers.rabbitmq_setRPCQueueClient(loc(prefix + ".rpc"), [&, p](bool f, basic::ByteDataWithID &&d) { receive(p, f, std::move(d)); }));
        } else {
            for (int p = 0; p < peers; ++p)
                receivers.rabbitmq_addExchangeSubscriptionClient(loc("amq.topic[durable=true]"), prefix + ".#", [&, p](basic::ByteDataWithTopic &&d) { receive(p, true, {"", std::move(d.content)}); });
        }
        auto publish = senders.rabbitmq_getExchangePublisher(loc("amq.topic"));
        auto begin = Clock::now(), end = begin + std::chrono::seconds(duration);
        std::vector<std::thread> producers;
        for (int t = 0; t < threads; ++t)
            producers.emplace_back([&, t] {
                try {
                    uint64_t seq = 0;
                    auto nextSend = begin;
                    while (Clock::now() < end) {
                        if (rate) {
                            std::this_thread::sleep_until(nextSend);
                            nextSend += std::chrono::nanoseconds(1000000000ULL * threads / rate);
                        }
                        {
                            std::unique_lock<std::mutex> lock(mutex);
                            if (!cv.wait_until(lock, end, [&] { return failed || sent - received / (rpc ? 1 : peers) < static_cast<uint64_t>(window); }) || failed || Clock::now() >= end)
                                break;
                            ++sent;
                        }
                        Header h{static_cast<uint64_t>(t), seq++, nanos(), PayloadMagic};
                        auto content = makePayload(h, bytes);
                        if (rpc)
                            requesters[(h.sequence * threads + t) % peers]({requestId(h), std::move(content)});
                        else
                            publish({prefix + ".data", std::move(content)});
                    }
                } catch (std::exception const &e) {
                    std::lock_guard<std::mutex> lock(mutex);
                    failed = true;
                    failure = e.what();
                    cv.notify_all();
                }
            });
        for (auto &p : producers)
            p.join();
        {
            std::unique_lock<std::mutex> lock(mutex);
            if (!cv.wait_for(lock, std::chrono::seconds(15), [&] { return received == sent * (rpc ? 1 : peers); })) {
                failed = true;
                failure = "drain timeout";
            }
        }
        auto elapsed = std::chrono::duration<double>(Clock::now() - begin).count();
        // Drain ACKs and allow management polling to observe a quiescent connection.
        std::this_thread::sleep_for(std::chrono::seconds(settleSeconds));
        std::lock_guard<std::mutex> lock(mutex);
        latencies.sort();
        bool pass = !failed && !errors && !duplicates && !gaps && sent > 0;
        std::cout << "{\"pass\":" << (pass ? "true" : "false") << ",\"sent\":" << sent << ",\"received\":" << received << ",\"corrupt\":" << errors << ",\"duplicates\":" << duplicates
                  << ",\"gaps\":" << gaps << ",\"elapsed\":" << elapsed << ",\"messages_per_second\":" << sent / elapsed << ",\"latency_samples\":" << latencies.size()
                  << ",\"p50_us\":" << latencies.percentile(.5) << ",\"p95_us\":" << latencies.percentile(.95) << ",\"p99_us\":" << latencies.percentile(.99) << "}\n";
        if (failed)
            std::cerr << failure << "\n";
        return pass ? 0 : 1;
    } catch (std::exception const &e) {
        std::cerr << e.what() << "\n";
        return 1;
    }
}
