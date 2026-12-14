#include <tm_kit/transport/rabbitmq/RabbitMQComponent.hpp>
#include <tm_kit/transport/TLSConfigurationComponent.hpp>

#include <thread>
#include <charconv>
#include <cstdint>
#include <mutex>
#include <atomic>
#include <condition_variable>
#include <vector>
#include <unordered_set>
#include <unordered_map>

#ifdef _MSC_VER
#include <winsock.h>
#else
#include <sys/time.h>
#endif

#if defined(__has_include)
#if __has_include(<rabbitmq-c/amqp.h>)
#include <rabbitmq-c/amqp.h>
#include <rabbitmq-c/tcp_socket.h>
#include <rabbitmq-c/ssl_socket.h>
#else
#include <amqp.h>
#include <amqp_tcp_socket.h>
#include <amqp_ssl_socket.h>
#endif
#else
#include <amqp.h>
#include <amqp_tcp_socket.h>
#include <amqp_ssl_socket.h>
#endif

#include <boost/algorithm/string.hpp>

namespace dev::cd606::tm::transport::rabbitmq
{

    class RabbitMQComponentImpl {
    private:
        struct ConnectionDeleter {
            void operator()(amqp_connection_state_t connection) const
            {
                if (connection)
                    amqp_destroy_connection(connection);
            }
        };
        using ConnectionGuard = std::unique_ptr<amqp_connection_state_t_, ConnectionDeleter>;

        // A consumer owns its AMQP connection until its worker exits. The owner
        // may reclaim the thread object only after this cleanup has finished.
        struct ConsumerExitGuard {
            amqp_connection_state_t &connection;
            std::atomic<bool> &finished;
            ~ConsumerExitGuard()
            {
                ConnectionDeleter{}(connection);
                connection = nullptr;
                finished = true;
            }
        };

        static amqp_connection_state_t createConnection(ConnectionLocator const &l, TLSClientConfigurationComponent const *config)
        {
            auto conn = amqp_new_connection();
            ConnectionGuard guard{conn};
            amqp_socket_t *socket = nullptr;
            int port = 0;

            auto sslInfo = config ? (config->getConfigurationItem(TLSClientInfoKey{l.host(), l.port()})) : std::nullopt;
            if (sslInfo) {
                socket = amqp_ssl_socket_new(conn);
                if (!socket) {
                    throw RabbitMQComponentException("Cannot open RabbitMQ socket to " + l.toPrintFormat());
                }
                amqp_ssl_socket_set_verify_peer(socket, 0);
                amqp_ssl_socket_set_verify_hostname(socket, 0);
                auto caCert = sslInfo->caCertificateFile;
                if (caCert != "") {
                    if (amqp_ssl_socket_set_cacert(socket, caCert.c_str()) != AMQP_STATUS_OK) {
                        throw RabbitMQComponentException("Cannot set RabbitMQ CA Cert for " + l.toPrintFormat());
                    }
                }
                auto clientCert = sslInfo->clientCertificateFile;
                auto clientKey = sslInfo->clientKeyFile;
                if (clientCert != "" && clientKey != "") {
                    if (amqp_ssl_socket_set_key(socket, clientCert.c_str(), clientKey.c_str()) != AMQP_STATUS_OK) {
                        throw RabbitMQComponentException("Cannot set RabbitMQ client key for " + l.toPrintFormat());
                    }
                }
                port = (l.port() == 0 ? 5671 : l.port());
            } else {
                socket = amqp_tcp_socket_new(conn);
                if (!socket) {
                    throw RabbitMQComponentException("Cannot open RabbitMQ socket to " + l.toPrintFormat());
                }
                port = (l.port() == 0 ? 5672 : l.port());
            }

            struct timeval tv{1, 0};
            auto status = amqp_socket_open_noblock(socket, l.host().c_str(), port, &tv);
            if (status != AMQP_STATUS_OK) {
                throw RabbitMQComponentException("Cannot connect RabbitMQ socket to " + l.toPrintFormat());
            }
            if (amqp_login(conn, l.query("vhost", "/").c_str(), 0, 131072, 0, AMQP_SASL_METHOD_PLAIN, l.userName().c_str(), l.password().c_str()).reply_type != AMQP_RESPONSE_NORMAL) {
                throw RabbitMQComponentException("Cannot log into RabbitMQ " + l.toPrintFormat());
            }
            amqp_channel_open(conn, 1);
            if (amqp_get_rpc_reply(conn).reply_type != AMQP_RESPONSE_NORMAL) {
                throw RabbitMQComponentException("Cannot open RabbitMQ channel for " + l.toPrintFormat());
            }
            guard.release();
            return conn;
        }

        struct EnvelopeGuard {
            enum class Disposition { Requeue, Discard, Settled };
            amqp_envelope_t *envelope;
            amqp_connection_state_t connection;
            Disposition disposition = Disposition::Requeue;
            ~EnvelopeGuard()
            {
                if (disposition != Disposition::Settled)
                    amqp_basic_reject(connection, 1, envelope->delivery_tag, disposition == Disposition::Requeue);
                amqp_destroy_envelope(envelope);
            }
            void processing()
            {
                // Explicit filters and callback exceptions discard poison data.
                disposition = Disposition::Discard;
            }
            void ack(std::atomic<bool> &running)
            {
                // An ACK failure is uncertain. Close the connection without
                // issuing a contradictory reject for the same delivery.
                disposition = Disposition::Settled;
                if (amqp_basic_ack(connection, 1, envelope->delivery_tag, false) != AMQP_STATUS_OK) {
                    running = false;
                    throw RabbitMQComponentException("RabbitMQ acknowledgement failed");
                }
            }
        };
        static bool hasDelivery(amqp_rpc_reply_t const &r, std::atomic<bool> &running)
        {
            if (r.reply_type == AMQP_RESPONSE_NORMAL)
                return true;
            if (r.reply_type == AMQP_RESPONSE_LIBRARY_EXCEPTION && r.library_error == AMQP_STATUS_TIMEOUT)
                return false;
            std::cerr << "RabbitMQ consumer stopped: reply_type=" << r.reply_type << " library_error=" << r.library_error << "\n";
            running = false;
            return false;
        }

        static void handleConsumerException(RabbitMQComponent::ExceptionPolicy policy, char const *consumerName, std::exception const &exception, std::atomic<bool> &running)
        {
            if (policy == RabbitMQComponent::Ignore)
                return;
            if (policy == RabbitMQComponent::IgnoreForWriteAndStopForRead) {
                std::cerr << "RabbitMQComponent " << consumerName << " exception: " << exception.what() << "\n";
            } else {
                std::cerr << "RabbitMQ consumer exception: " << exception.what() << "\n";
            }
            running = false;
        }

        class OneExchangeSubscriptionConnection {
        private:
            amqp_connection_state_t connection_;
            ConnectionLocator locator_;
            std::function<void(basic::ByteDataWithTopic &&)> callback_;
            std::optional<WireToUserHook> wireToUserHook_;
            std::thread th_;
            std::atomic<bool> running_;
            std::atomic<bool> finished_{false};
            RabbitMQComponent::ExceptionPolicy exceptionPolicy_;
            void run()
            {
                ConsumerExitGuard cleanup{connection_, finished_};
                while (running_) {
                    try {
                        amqp_rpc_reply_t res;
                        amqp_envelope_t envelop;

                        amqp_maybe_release_buffers(connection_);
                        struct timeval tv{1, 0};
                        res = amqp_consume_message(connection_, &envelop, &tv, 0);
                        if (hasDelivery(res, running_)) {
                            EnvelopeGuard guard{&envelop, connection_};
                            if (running_) {
                                guard.processing();
                                if (wireToUserHook_) {
                                    auto b = (wireToUserHook_->hook)(basic::ByteDataView{std::string_view((char const *)envelop.message.body.bytes, envelop.message.body.len)});
                                    if (!b)
                                        continue;
                                    callback_({std::string((char const *)envelop.routing_key.bytes, envelop.routing_key.len), std::move(b->content)});
                                } else {
                                    callback_(
                                        {std::string((char const *)envelop.routing_key.bytes, envelop.routing_key.len),
                                         std::string((char const *)envelop.message.body.bytes, envelop.message.body.len)});
                                }
                                guard.ack(running_);
                            }
                        }
                    } catch (std::exception &ex) {
                        handleConsumerException(exceptionPolicy_, "exchange subscription client", ex, running_);
                    }
                }
            }

        public:
            OneExchangeSubscriptionConnection(
                RabbitMQComponent::ExceptionPolicy exceptionPolicy,
                ConnectionLocator const &l,
                std::string const &topic,
                std::function<void(basic::ByteDataWithTopic &&)> callback,
                std::optional<WireToUserHook> wireToUserHook,
                TLSClientConfigurationComponent const *config)
                : connection_(createConnection(l, config))
                , locator_(l)
                , callback_(callback)
                , wireToUserHook_(wireToUserHook)
                , th_()
                , running_(true)
                , exceptionPolicy_(exceptionPolicy)
            {
                ConnectionGuard constructionGuard{connection_};
                amqp_exchange_declare(
                    connection_,
                    1,
                    amqp_cstring_bytes(l.identifier().c_str()),
                    amqp_cstring_bytes("topic"),
                    (l.query("passive", "false") == "true"),
                    (l.query("durable", "false") == "true"),
                    (l.query("auto_delete", "false") == "true"),
                    false,
                    amqp_empty_table);
                if (amqp_get_rpc_reply(connection_).reply_type != AMQP_RESPONSE_NORMAL) {
                    throw RabbitMQComponentException("Cannot declare RabbitMQ exchange for " + l.toPrintFormat());
                }
                auto q = amqp_queue_declare(connection_, 1, amqp_cstring_bytes(""), false, false, true, true, amqp_empty_table);
                if (amqp_get_rpc_reply(connection_).reply_type != AMQP_RESPONSE_NORMAL) {
                    throw RabbitMQComponentException("Cannot declare RabbitMQ queue for " + l.toPrintFormat());
                }
                std::string queueName{(char *)q->queue.bytes, q->queue.len};
                amqp_queue_bind(connection_, 1, amqp_cstring_bytes(queueName.c_str()), amqp_cstring_bytes(l.identifier().c_str()), amqp_cstring_bytes(topic.c_str()), amqp_empty_table);
                if (amqp_get_rpc_reply(connection_).reply_type != AMQP_RESPONSE_NORMAL) {
                    throw RabbitMQComponentException("Cannot bind RabbitMQ queue for " + l.toPrintFormat());
                }
                amqp_basic_consume(connection_, 1, amqp_cstring_bytes(queueName.c_str()), amqp_cstring_bytes(queueName.c_str()), false, false, false, amqp_empty_table);
                if (amqp_get_rpc_reply(connection_).reply_type != AMQP_RESPONSE_NORMAL) {
                    throw RabbitMQComponentException("Cannot consume on RabbitMQ queue for " + l.toPrintFormat());
                }
                th_ = std::thread(&OneExchangeSubscriptionConnection::run, this);
                constructionGuard.release();
            }
            bool onWorkerThread() const
            {
                return th_.get_id() == std::this_thread::get_id();
            }
            void wait()
            {
                if (th_.joinable()) th_.join();
            }
            bool finished() const
            {
                return finished_;
            }
            void stop()
            {
                running_ = false;
            }
            ~OneExchangeSubscriptionConnection()
            {
                running_ = false;
                try {
                    th_.join();
                } catch (std::system_error const &) {
                }
                if (connection_)
                    amqp_destroy_connection(connection_);
            }
            std::thread::native_handle_type getThreadHandle()
            {
                return th_.native_handle();
            }
            ConnectionLocator const &connectionLocator() const
            {
                return locator_;
            }
        };
        std::unordered_map<uint32_t, std::unique_ptr<OneExchangeSubscriptionConnection>> exchangeSubscriptionConnections_;

        static std::optional<std::string> exchangeExpiration(ConnectionLocator const &locator)
        {
            auto value = locator.query("ttl_ms", "0");
            std::uint64_t milliseconds = 0;
            auto end = value.data() + value.size();
            auto parsed = std::from_chars(value.data(), end, milliseconds);
            // RabbitMQ 3.13 limits message expiry to ten years.
            constexpr std::uint64_t maxTtlMilliseconds = 315360000000ULL;
            if (parsed.ec != std::errc{} || parsed.ptr != end || milliseconds > maxTtlMilliseconds)
                throw RabbitMQComponentException("RabbitMQ ttl_ms must be an integer between 0 and 315360000000");
            // AMQP expiration=0 means immediate expiry, so omit the property
            // entirely when the caller requests no publisher-imposed TTL.
            if (milliseconds == 0)
                return std::nullopt;
            return std::to_string(milliseconds);
        }

        class OnePublishingConnection {
            amqp_connection_state_t connection_;
            std::mutex mutex_;
            RabbitMQComponent::ExceptionPolicy exceptionPolicy_;
            bool publish(std::string const &exchange, std::string const &key, amqp_basic_properties_t *properties, std::string const &message)
            {
                // rabbitmq-c connections are shared by callers and need serialized writes.
                std::lock_guard<std::mutex> lock(mutex_);
                try {
                    auto status = amqp_basic_publish(
                        connection_,
                        1,
                        amqp_cstring_bytes(exchange.c_str()),
                        amqp_cstring_bytes(key.c_str()),
                        false, // mandatory
                        false,
                        properties,
                        amqp_bytes_t{message.size(), const_cast<char *>(message.data())});
                    if (status != AMQP_STATUS_OK)
                        throw RabbitMQComponentException(std::string("RabbitMQ publish failed: ") + amqp_error_string2(status));
                    return true;
                } catch (std::exception const &exception) {
                    if (exceptionPolicy_ == RabbitMQComponent::Throw)
                        throw;
                    if (exceptionPolicy_ != RabbitMQComponent::Ignore)
                        std::cerr << exception.what() << "\n";
                    return false;
                }
            }

        public:
            OnePublishingConnection(RabbitMQComponent::ExceptionPolicy policy, ConnectionLocator const &l, TLSClientConfigurationComponent const *config)
                : connection_(createConnection(l, config))
                , exceptionPolicy_(policy)
            {
            }
            ~OnePublishingConnection()
            {
                amqp_destroy_connection(connection_);
            }
            bool publishOnExchange(std::string const &exchange, basic::ByteDataWithTopic &&data, std::optional<std::string> const &expiration)
            {
                amqp_basic_properties_t props{};
                props._flags = AMQP_BASIC_DELIVERY_MODE_FLAG;
                props.delivery_mode = AMQP_DELIVERY_NONPERSISTENT;
                if (expiration) {
                    props._flags |= AMQP_BASIC_EXPIRATION_FLAG;
                    props.expiration = amqp_cstring_bytes(expiration->c_str());
                }
                return publish(exchange, data.topic, &props, data.content);
            }
            bool publishOnQueue(std::string const &queue, amqp_basic_properties_t *props, std::string const &message)
            {
                return publish("", queue, props, message);
            }
        };
        std::unordered_map<ConnectionLocator, std::unique_ptr<OnePublishingConnection>> publishingConnections_;

        class OneRPCQueueClientConnection {
        private:
            amqp_connection_state_t connection_;
            ConnectionLocator locator_;
            std::string rpcQueue_, localQueue_;
            struct OneClientInfo {
                std::function<void(bool, basic::ByteDataWithID &&)> callback_;
                std::optional<WireToUserHook> wireToUserHook_;
                std::recursive_mutex callbackMutex_;
                bool active_ = true;
                OneClientInfo(std::function<void(bool, basic::ByteDataWithID &&)> callback, std::optional<WireToUserHook> hook)
                    : callback_(std::move(callback)), wireToUserHook_(std::move(hook)) {}
            };
            uint32_t clientCounter_;
            std::unordered_map<uint32_t, std::shared_ptr<OneClientInfo>> clients_;
            std::unordered_map<uint32_t, std::unordered_set<std::string>> clientToIDMap_;
            std::unordered_map<std::string, uint32_t> idToClientMap_;
            std::mutex clientsMutex_;
            std::thread th_;
            std::atomic<bool> running_;
            std::atomic<bool> finished_{false};
            OnePublishingConnection *publishing_;
            bool persistent_;
            RabbitMQComponent::ExceptionPolicy exceptionPolicy_;

            void run()
            {
                ConsumerExitGuard cleanup{connection_, finished_};
                while (running_) {
                    try {
                        amqp_rpc_reply_t res;
                        amqp_envelope_t envelop;

                        amqp_maybe_release_buffers(connection_);
                        struct timeval tv{1, 0};
                        res = amqp_consume_message(connection_, &envelop, &tv, 0);
                        if (hasDelivery(res, running_)) {
                            EnvelopeGuard guard{&envelop, connection_};
                            if (running_) {
                                guard.processing();
                                std::string corrID{(char *)envelop.message.properties.correlation_id.bytes, envelop.message.properties.correlation_id.len};
                                bool isFinal =
                                    (((envelop.message.properties._flags & AMQP_BASIC_CONTENT_TYPE_FLAG) != 0) &&
                                     (std::string_view((char *)envelop.message.properties.content_type.bytes, envelop.message.properties.content_type.len) == "final"));
                                std::shared_ptr<OneClientInfo> client;
                                {
                                    std::lock_guard<std::mutex> lock(clientsMutex_);
                                    auto route = idToClientMap_.find(corrID);
                                    if (route != idToClientMap_.end()) {
                                        auto found = clients_.find(route->second);
                                        if (found != clients_.end())
                                            client = found->second;
                                        if (isFinal) {
                                            clientToIDMap_[route->second].erase(corrID);
                                            idToClientMap_.erase(route);
                                        }
                                    }
                                }
                                if (client) {
                                    std::lock_guard<std::recursive_mutex> callbackLock(client->callbackMutex_);
                                    if (!client->active_) continue;
                                    if (client->wireToUserHook_) {
                                        auto d = client->wireToUserHook_->hook(
                                            basic::ByteDataView{std::string_view(static_cast<char *>(envelop.message.body.bytes), envelop.message.body.len)});
                                        if (d)
                                            client->callback_(isFinal, {corrID, std::move(d->content)});
                                        else
                                            continue;
                                    } else
                                        client->callback_(isFinal, {corrID, std::string(static_cast<char *>(envelop.message.body.bytes), envelop.message.body.len)});
                                }
                                guard.ack(running_);
                            }
                        }
                    } catch (std::exception const &ex) {
                        handleConsumerException(exceptionPolicy_, "RPC queue client", ex, running_);
                    }
                }
            }

        public:
            OneRPCQueueClientConnection(
                RabbitMQComponent::ExceptionPolicy exceptionPolicy,
                ConnectionLocator const &l,
                OnePublishingConnection *publishing,
                TLSClientConfigurationComponent const *config)
                : connection_(createConnection(l, config))
                , locator_(l)
                , rpcQueue_(l.identifier())
                , localQueue_("")
                , clientCounter_(0)
                , clients_()
                , clientToIDMap_()
                , idToClientMap_()
                , clientsMutex_()
                , th_()
                , running_(true)
                , publishing_(publishing)
                , persistent_(l.query("persistent", "false") == "true")
                , exceptionPolicy_(exceptionPolicy)
            {
                ConnectionGuard constructionGuard{connection_};
                auto q = amqp_queue_declare(connection_, 1, amqp_cstring_bytes(""), false, false, true, true, amqp_empty_table);
                if (amqp_get_rpc_reply(connection_).reply_type != AMQP_RESPONSE_NORMAL) {
                    throw RabbitMQComponentException("Cannot declare RabbitMQ queue for " + l.toPrintFormat());
                }
                localQueue_ = std::string{(char *)q->queue.bytes, q->queue.len};
                amqp_basic_consume(connection_, 1, amqp_cstring_bytes(localQueue_.c_str()), amqp_cstring_bytes(localQueue_.c_str()), false, false, false, amqp_empty_table);
                if (amqp_get_rpc_reply(connection_).reply_type != AMQP_RESPONSE_NORMAL) {
                    throw RabbitMQComponentException("Cannot consume on RabbitMQ queue for " + l.toPrintFormat());
                }
                th_ = std::thread(&OneRPCQueueClientConnection::run, this);
                constructionGuard.release();
            }
            ConnectionLocator const &connectionLocator() const { return locator_; }
            bool onWorkerThread() const
            {
                return th_.get_id() == std::this_thread::get_id();
            }
            void wait()
            {
                if (th_.joinable()) th_.join();
            }
            bool finished() const
            {
                return finished_;
            }
            void stop()
            {
                running_ = false;
            }
            ~OneRPCQueueClientConnection()
            {
                running_ = false;
                try {
                    th_.join();
                } catch (std::system_error const &) {
                }
                if (connection_)
                    amqp_destroy_connection(connection_);
            }
            uint32_t addClient(std::function<void(bool, basic::ByteDataWithID &&)> callback, std::optional<WireToUserHook> wireToUserHook)
            {
                std::lock_guard<std::mutex> _(clientsMutex_);
                clients_[++clientCounter_] = std::make_shared<OneClientInfo>(callback, wireToUserHook);
                return clientCounter_;
            }
            std::function<void()> removeClient(uint32_t clientNumber, bool &empty)
            {
                std::lock_guard<std::mutex> _(clientsMutex_);
                auto iter = clientToIDMap_.find(clientNumber);
                if (iter != clientToIDMap_.end()) {
                    for (auto const &id : iter->second) {
                        idToClientMap_.erase(id);
                    }
                    clientToIDMap_.erase(iter);
                }
                auto found = clients_.find(clientNumber);
                auto client = found == clients_.end() ? nullptr : found->second;
                clients_.erase(clientNumber);
                empty = clients_.empty();
                return [client] {
                    if (client) {
                        std::lock_guard<std::recursive_mutex> callbackLock(client->callbackMutex_);
                        client->active_ = false;
                    }
                };
            }
            void sendRequest(uint32_t clientNumber, basic::ByteDataWithID &&data)
            {
                amqp_basic_properties_t props{};
                props._flags = AMQP_BASIC_CORRELATION_ID_FLAG | AMQP_BASIC_REPLY_TO_FLAG | AMQP_BASIC_DELIVERY_MODE_FLAG | AMQP_BASIC_EXPIRATION_FLAG;
                props.correlation_id = amqp_cstring_bytes(data.id.c_str());
                props.reply_to = amqp_cstring_bytes(localQueue_.c_str());
                props.delivery_mode = (persistent_ ? AMQP_DELIVERY_PERSISTENT : AMQP_DELIVERY_NONPERSISTENT);
                props.expiration = amqp_cstring_bytes("5000");

                {
                    std::lock_guard<std::mutex> _(clientsMutex_);
                    if (!running_ || clients_.find(clientNumber) == clients_.end()) {
                        if (exceptionPolicy_ == RabbitMQComponent::Throw)
                            throw RabbitMQComponentException("RabbitMQ client stopped");
                        if (exceptionPolicy_ != RabbitMQComponent::Ignore)
                            std::cerr << "RabbitMQ client stopped\n";
                        return;
                    }
                    clientToIDMap_[clientNumber].insert(data.id);
                    idToClientMap_[data.id] = clientNumber;
                }

                try {
                    if (publishing_->publishOnQueue(rpcQueue_, &props, data.content))
                        return;
                } catch (...) {
                    std::lock_guard<std::mutex> lock(clientsMutex_);
                    clientToIDMap_[clientNumber].erase(data.id);
                    idToClientMap_.erase(data.id);
                    throw;
                }
                std::lock_guard<std::mutex> lock(clientsMutex_);
                clientToIDMap_[clientNumber].erase(data.id);
                idToClientMap_.erase(data.id);
            }
            std::thread::native_handle_type getThreadHandle()
            {
                return th_.native_handle();
            }
        };
        std::unordered_map<ConnectionLocator, std::shared_ptr<OneRPCQueueClientConnection>> rpcQueueClientConnections_;

        class OneRPCQueueServerConnection {
        private:
            amqp_connection_state_t connection_;
            std::string rpcQueue_;
            std::function<void(basic::ByteDataWithID &&)> callback_;
            std::optional<WireToUserHook> wireToUserHook_;
            struct ReplyRoute { std::string queue; };
            using Route = std::shared_ptr<ReplyRoute>;
            std::unordered_map<std::string, Route> replyQueueMap_;
            void eraseRoute(std::string const &id, Route const &route)
            {
                std::lock_guard<std::mutex> lock(mutex_);
                auto found = replyQueueMap_.find(id);
                if (found != replyQueueMap_.end() && found->second == route) replyQueueMap_.erase(found);
            }
            std::thread th_;
            std::mutex mutex_;
            std::atomic<bool> running_;
            std::atomic<bool> finished_{false};
            OnePublishingConnection *publishing_;
            RabbitMQComponent::ExceptionPolicy exceptionPolicy_;
            void run()
            {
                ConsumerExitGuard cleanup{connection_, finished_};
                while (running_) {
                    try {
                        amqp_rpc_reply_t res;
                        amqp_envelope_t envelop;

                        amqp_maybe_release_buffers(connection_);
                        struct timeval tv{1, 0};
                        res = amqp_consume_message(connection_, &envelop, &tv, 0);
                        if (hasDelivery(res, running_)) {
                            EnvelopeGuard guard{&envelop, connection_};

                            if (running_) {
                                guard.processing();
                                std::string corrID{static_cast<char *>(envelop.message.properties.correlation_id.bytes), envelop.message.properties.correlation_id.len};
                                std::string content;
                                if (wireToUserHook_) {
                                    auto decoded = wireToUserHook_->hook(basic::ByteDataView{std::string_view(static_cast<char *>(envelop.message.body.bytes), envelop.message.body.len)});
                                    if (!decoded) continue;
                                    content = std::move(decoded->content);
                                } else {
                                    content = std::string(static_cast<char *>(envelop.message.body.bytes), envelop.message.body.len);
                                }
                                auto route = std::make_shared<ReplyRoute>(ReplyRoute{
                                    std::string(static_cast<char *>(envelop.message.properties.reply_to.bytes), envelop.message.properties.reply_to.len)});
                                {
                                    std::lock_guard<std::mutex> lock(mutex_);
                                    replyQueueMap_[corrID] = route;
                                }
                                try {
                                    callback_({corrID, std::move(content)});
                                } catch (...) {
                                    eraseRoute(corrID, route);
                                    throw;
                                }
                                guard.ack(running_);
                            }
                        }
                    } catch (std::exception &ex) {
                        handleConsumerException(exceptionPolicy_, "RPC queue server", ex, running_);
                    }
                }
            }

        public:
            OneRPCQueueServerConnection(
                RabbitMQComponent::ExceptionPolicy exceptionPolicy,
                ConnectionLocator const &l,
                std::function<void(basic::ByteDataWithID &&)> callback,
                std::optional<WireToUserHook> wireToUserHook,
                OnePublishingConnection *publishing,
                TLSClientConfigurationComponent const *config)
                : connection_(createConnection(l, config))
                , rpcQueue_(l.identifier())
                , callback_(callback)
                , wireToUserHook_(wireToUserHook)
                , replyQueueMap_()
                , th_()
                , mutex_()
                , running_(true)
                , publishing_(publishing)
                , exceptionPolicy_(exceptionPolicy)
            {
                ConnectionGuard constructionGuard{connection_};
                amqp_queue_declare(
                    connection_,
                    1,
                    amqp_cstring_bytes(rpcQueue_.c_str()),
                    false //passive
                    ,
                    false //durable
                    ,
                    false //exclusive
                    ,
                    false //auto_delete
                    ,
                    amqp_empty_table);
                if (amqp_get_rpc_reply(connection_).reply_type != AMQP_RESPONSE_NORMAL) {
                    throw RabbitMQComponentException("Cannot declare RabbitMQ queue for " + l.toPrintFormat());
                }
                amqp_basic_consume(
                    connection_,
                    1,
                    amqp_cstring_bytes(rpcQueue_.c_str()),
                    amqp_cstring_bytes(rpcQueue_.c_str()),
                    true //no_local
                    ,
                    false //no_ack
                    ,
                    false,
                    amqp_empty_table);
                if (amqp_get_rpc_reply(connection_).reply_type != AMQP_RESPONSE_NORMAL) {
                    throw RabbitMQComponentException("Cannot consume on RabbitMQ queue for " + l.toPrintFormat());
                }
                amqp_basic_qos(connection_, 1, 0, 0, false);
                if (amqp_get_rpc_reply(connection_).reply_type != AMQP_RESPONSE_NORMAL) {
                    throw RabbitMQComponentException("Cannot set QoS on RabbitMQ queue for " + l.toPrintFormat());
                }
                th_ = std::thread(&OneRPCQueueServerConnection::run, this);
                constructionGuard.release();
            }
            ~OneRPCQueueServerConnection()
            {
                running_ = false;
                try {
                    th_.join();
                } catch (std::system_error const &) {
                }
                if (connection_)
                    amqp_destroy_connection(connection_);
            }
            void sendReply(bool isFinal, basic::ByteDataWithID &&data)
            {
                Route route;
                {
                    std::lock_guard<std::mutex> _(mutex_);
                    auto iter = replyQueueMap_.find(data.id);
                    if (iter == replyQueueMap_.end()) {
                        return;
                    }
                    route = iter->second;
                }
                amqp_basic_properties_t props;
                if (isFinal) {
                    props._flags = AMQP_BASIC_CORRELATION_ID_FLAG | AMQP_BASIC_REPLY_TO_FLAG | AMQP_BASIC_CONTENT_TYPE_FLAG;
                } else {
                    props._flags = AMQP_BASIC_CORRELATION_ID_FLAG | AMQP_BASIC_REPLY_TO_FLAG;
                }

                props.correlation_id = amqp_cstring_bytes(data.id.c_str());
                props.reply_to = amqp_cstring_bytes(rpcQueue_.c_str());
                if (isFinal) {
                    props.content_type = amqp_cstring_bytes("final");
                }
                if (publishing_->publishOnQueue(route->queue, &props, data.content) && isFinal)
                    eraseRoute(data.id, route);
            }
            std::thread::native_handle_type getThreadHandle()
            {
                return th_.native_handle();
            }
        };
        std::unordered_map<ConnectionLocator, std::unique_ptr<OneRPCQueueServerConnection>> rpcQueueServerConnections_;

        std::vector<std::shared_ptr<OneRPCQueueClientConnection>> retiredClients_;
        std::vector<std::unique_ptr<OneExchangeSubscriptionConnection>> retiredSubscriptions_;
        std::mutex mutex_;
        uint32_t counter_;

        RabbitMQComponent::ExceptionPolicy exceptionPolicy_;

        void reap()
        {
            for (auto it = retiredClients_.begin(); it != retiredClients_.end();) {
                if ((*it)->finished())
                    it = retiredClients_.erase(it);
                else
                    ++it;
            }
            for (auto it = retiredSubscriptions_.begin(); it != retiredSubscriptions_.end();) {
                if ((*it)->finished())
                    it = retiredSubscriptions_.erase(it);
                else
                    ++it;
            }
        }
        OnePublishingConnection *publishingConnection(ConnectionLocator const &l, TLSClientConfigurationComponent const *config)
        {
            std::lock_guard<std::mutex> _(mutex_);
            return publishingConnectionNoLock(l, config);
        }
        OnePublishingConnection *publishingConnectionNoLock(ConnectionLocator const &l, TLSClientConfigurationComponent const *config)
        {
            // Only vhost is a locator property consumed by createConnection.
            // TLS selection uses host/port through the configuration component.
            auto basicPortion = l.copyOfBasicPortionWithoutProperties().addProperty("vhost", l.query("vhost", "/"));
            auto iter = publishingConnections_.find(basicPortion);
            if (iter == publishingConnections_.end()) {
                iter = publishingConnections_.insert({basicPortion, std::make_unique<OnePublishingConnection>(exceptionPolicy_, basicPortion, config)}).first;
            }
            return iter->second.get();
        }
        std::shared_ptr<OneRPCQueueClientConnection> createRpcQueueClientConnectionNoLock(ConnectionLocator const &l, TLSClientConfigurationComponent const *config)
        {
            reap();
            auto iter = rpcQueueClientConnections_.find(l);
            if (iter == rpcQueueClientConnections_.end()) {
                iter = rpcQueueClientConnections_.insert({l, std::make_shared<OneRPCQueueClientConnection>(exceptionPolicy_, l, publishingConnectionNoLock(l, config), config)}).first;
            }
            return iter->second;
        }
        OneRPCQueueServerConnection *createRpcQueueServerConnection(
            ConnectionLocator const &l,
            std::function<void(basic::ByteDataWithID &&)> handler,
            std::optional<WireToUserHook> wireToUserHook,
            TLSClientConfigurationComponent const *config)
        {
            std::lock_guard<std::mutex> _(mutex_);
            auto iter = rpcQueueServerConnections_.find(l);
            if (iter != rpcQueueServerConnections_.end()) {
                throw RabbitMQComponentException("Cannot create duplicate RPC Queue server connection for " + l.toSerializationFormat());
            }
            iter = rpcQueueServerConnections_.insert({l, std::make_unique<OneRPCQueueServerConnection>(exceptionPolicy_, l, handler, wireToUserHook, publishingConnectionNoLock(l, config), config)})
                       .first;
            return iter->second.get();
        }

    public:
        RabbitMQComponentImpl(RabbitMQComponent::ExceptionPolicy exceptionPolicy)
            : exchangeSubscriptionConnections_()
            , publishingConnections_()
            , rpcQueueClientConnections_()
            , rpcQueueServerConnections_()
            , mutex_()
            , counter_(0)
            , exceptionPolicy_(exceptionPolicy)
        {
        }
        ~RabbitMQComponentImpl()
        {
            exchangeSubscriptionConnections_.clear();
            rpcQueueClientConnections_.clear();
            retiredClients_.clear();
            retiredSubscriptions_.clear();
            rpcQueueServerConnections_.clear();
            publishingConnections_.clear();
        }
        uint32_t addExchangeSubscriptionClient(
            ConnectionLocator const &locator,
            std::string const &topic,
            std::function<void(basic::ByteDataWithTopic &&)> client,
            std::optional<WireToUserHook> wireToUserHook,
            TLSClientConfigurationComponent const *config)
        {
            std::lock_guard<std::mutex> _(mutex_);
            reap();
            exchangeSubscriptionConnections_.insert(std::make_pair(++counter_, std::make_unique<OneExchangeSubscriptionConnection>(exceptionPolicy_, locator, topic, client, wireToUserHook, config)));
            return counter_;
        }
        void removeExchangeSubscriptionClient(uint32_t id)
        {
            std::unique_ptr<OneExchangeSubscriptionConnection> connection;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                auto found = exchangeSubscriptionConnections_.find(id);
                if (found == exchangeSubscriptionConnections_.end()) return;
                connection = std::move(found->second);
                exchangeSubscriptionConnections_.erase(found);
                connection->stop();
                if (connection->onWorkerThread()) {
                    retiredSubscriptions_.push_back(std::move(connection));
                    return;
                }
            }
            connection->wait();
        }
        std::function<void(basic::ByteDataWithTopic &&)>
        getExchangePublisher(ConnectionLocator const &locator, std::optional<UserToWireHook> userToWireHook, TLSClientConfigurationComponent const *config)
        {
            auto expiration = exchangeExpiration(locator);
            auto *conn = publishingConnection(locator, config);
            auto id = locator.identifier();
            if (userToWireHook) {
                auto hook = userToWireHook->hook;
                return [id, conn, hook, expiration](basic::ByteDataWithTopic &&data) {
                    auto x = hook(basic::ByteData{std::move(data.content)});
                    conn->publishOnExchange(id, {std::move(data.topic), std::move(x.content)}, expiration);
                };
            } else {
                return [id, conn, expiration](basic::ByteDataWithTopic &&data) { conn->publishOnExchange(id, std::move(data), expiration); };
            }
        }
        std::function<void(basic::ByteDataWithID &&)> setRPCQueueClient(
            ConnectionLocator const &locator,
            std::function<void(bool, basic::ByteDataWithID &&)> client,
            std::optional<ByteDataHookPair> hookPair,
            TLSClientConfigurationComponent const *config,
            uint32_t *clientNumberOutput)
        {
            std::optional<WireToUserHook> wireToUserHook;
            if (hookPair) {
                wireToUserHook = hookPair->wireToUser;
            } else {
                wireToUserHook = std::nullopt;
            }
            std::shared_ptr<OneRPCQueueClientConnection> conn;
            uint32_t clientNum;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                conn = createRpcQueueClientConnectionNoLock(locator, config);
                clientNum = conn->addClient(client, wireToUserHook);
            }
            if (clientNumberOutput) {
                *clientNumberOutput = clientNum;
            }
            if (hookPair && hookPair->userToWire) {
                auto hook = hookPair->userToWire->hook;
                return [weak = std::weak_ptr<OneRPCQueueClientConnection>(conn), clientNum, hook](basic::ByteDataWithID &&data) {
                    auto x = hook(basic::ByteData{std::move(data.content)});
                    auto conn = weak.lock();
                    if (!conn)
                        throw RabbitMQComponentException("RabbitMQ client stopped");
                    conn->sendRequest(clientNum, {data.id, std::move(x.content)});
                };
            } else {
                return [weak = std::weak_ptr<OneRPCQueueClientConnection>(conn), clientNum](basic::ByteDataWithID &&data) {
                    auto conn = weak.lock();
                    if (!conn)
                        throw RabbitMQComponentException("RabbitMQ client stopped");
                    conn->sendRequest(clientNum, std::move(data));
                };
            }
        }
        void removeRPCQueueClient(ConnectionLocator const &locator, uint32_t clientNumber)
        {
            std::shared_ptr<OneRPCQueueClientConnection> connection;
            std::function<void()> waitForCallback;
            bool empty = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                auto found = rpcQueueClientConnections_.find(locator);
                if (found == rpcQueueClientConnections_.end()) return;
                connection = found->second;
                waitForCallback = connection->removeClient(clientNumber, empty);
                if (empty) {
                    connection->stop();
                    rpcQueueClientConnections_.erase(found);
                    if (connection->onWorkerThread()) retiredClients_.push_back(connection);
                }
            }
            waitForCallback();
            if (empty && !connection->onWorkerThread()) connection->wait();
        }
        std::function<void(bool, basic::ByteDataWithID &&)> setRPCQueueServer(
            ConnectionLocator const &locator,
            std::function<void(basic::ByteDataWithID &&)> server,
            std::optional<ByteDataHookPair> hookPair,
            TLSClientConfigurationComponent const *config)
        {
            std::optional<WireToUserHook> wireToUserHook;
            if (hookPair) {
                wireToUserHook = hookPair->wireToUser;
            } else {
                wireToUserHook = std::nullopt;
            }
            auto *conn = createRpcQueueServerConnection(locator, server, wireToUserHook, config);
            if (hookPair && hookPair->userToWire) {
                auto hook = hookPair->userToWire->hook;
                return [conn, hook](bool isFinal, basic::ByteDataWithID &&data) {
                    auto x = hook(basic::ByteData{std::move(data.content)});
                    conn->sendReply(isFinal, {data.id, std::move(x.content)});
                };
            } else {
                return [conn](bool isFinal, basic::ByteDataWithID &&data) { conn->sendReply(isFinal, std::move(data)); };
            }
        }
        std::unordered_map<ConnectionLocator, std::thread::native_handle_type> threadHandles()
        {
            std::unordered_map<ConnectionLocator, std::thread::native_handle_type> retVal;
            std::lock_guard<std::mutex> _(mutex_);
            // Self-removal must finish on the worker itself. Keep these workers
            // visible until cleanup completes; active entries take precedence.
            for (auto &item : retiredSubscriptions_) {
                if (!item->finished()) retVal[item->connectionLocator()] = item->getThreadHandle();
            }
            for (auto &item : retiredClients_) {
                if (!item->finished()) retVal[item->connectionLocator()] = item->getThreadHandle();
            }
            for (auto &item : exchangeSubscriptionConnections_) {
                retVal[item.second->connectionLocator()] = item.second->getThreadHandle();
            }
            for (auto &item : rpcQueueClientConnections_) {
                retVal[item.first] = item.second->getThreadHandle();
            }
            for (auto &item : rpcQueueServerConnections_) {
                retVal[item.first] = item.second->getThreadHandle();
            }
            return retVal;
        }
    };

    RabbitMQComponent::RabbitMQComponent(RabbitMQComponent::ExceptionPolicy exceptionPolicy)
        : impl_(std::make_unique<RabbitMQComponentImpl>(exceptionPolicy))
    {
    }
    RabbitMQComponent::RabbitMQComponent(RabbitMQComponent &&) = default;
    RabbitMQComponent &RabbitMQComponent::operator=(RabbitMQComponent &&) = default;
    RabbitMQComponent::~RabbitMQComponent() = default;

    uint32_t RabbitMQComponent::rabbitmq_addExchangeSubscriptionClient(
        ConnectionLocator const &locator,
        std::string const &topic,
        std::function<void(basic::ByteDataWithTopic &&)> client,
        std::optional<WireToUserHook> wireToUserHook)
    {
        return impl_->addExchangeSubscriptionClient(locator, topic, client, wireToUserHook, dynamic_cast<TLSClientConfigurationComponent const *>(this));
    }
    void RabbitMQComponent::rabbitmq_removeExchangeSubscriptionClient(uint32_t id)
    {
        impl_->removeExchangeSubscriptionClient(id);
    }
    std::function<void(basic::ByteDataWithTopic &&)> RabbitMQComponent::rabbitmq_getExchangePublisher(ConnectionLocator const &locator, std::optional<UserToWireHook> userToWireHook)
    {
        return impl_->getExchangePublisher(locator, userToWireHook, dynamic_cast<TLSClientConfigurationComponent const *>(this));
    }
    std::function<void(basic::ByteDataWithID &&)> RabbitMQComponent::rabbitmq_setRPCQueueClient(
        ConnectionLocator const &locator,
        std::function<void(bool, basic::ByteDataWithID &&)> client,
        std::optional<ByteDataHookPair> hookPair,
        uint32_t *clientNumberOutput)
    {
        return impl_->setRPCQueueClient(locator, client, hookPair, dynamic_cast<TLSClientConfigurationComponent const *>(this), clientNumberOutput);
    }
    void RabbitMQComponent::rabbitmq_removeRPCQueueClient(ConnectionLocator const &locator, uint32_t clientNumber)
    {
        impl_->removeRPCQueueClient(locator, clientNumber);
    }
    std::function<void(bool, basic::ByteDataWithID &&)>
    RabbitMQComponent::rabbitmq_setRPCQueueServer(ConnectionLocator const &locator, std::function<void(basic::ByteDataWithID &&)> server, std::optional<ByteDataHookPair> hookPair)
    {
        return impl_->setRPCQueueServer(locator, server, hookPair, dynamic_cast<TLSClientConfigurationComponent const *>(this));
    }
    std::unordered_map<ConnectionLocator, std::thread::native_handle_type> RabbitMQComponent::rabbitmq_threadHandles()
    {
        return impl_->threadHandles();
    }

} // namespace dev::cd606::tm::transport::rabbitmq