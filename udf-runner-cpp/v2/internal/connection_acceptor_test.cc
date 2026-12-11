#include "assert_test_support.hpp"
#include <exasol/udf/v2/assert.hpp>
#include <exasol/udf/v2/internal/caller_thread_socket_connection_acceptor.hpp>
#include <exasol/udf/v2/internal/connection.hpp>
#include <exasol/udf/v2/linux_epoll.hpp>
#include <recording_logging_provider.hpp>

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

namespace
{

struct AssertionTerminatorSignal final : std::exception
{
};

using exasol::udf::v2::EpollInterest;
using exasol::udf::v2::EpollReadyEvent;
using exasol::udf::v2::EpollRegistration;
using exasol::udf::v2::EventFd;
using exasol::udf::v2::LinuxEpoll;
using exasol::udf::v2::detail::ScopedAssertionFailureTerminator;
using exasol::udf::v2::internal::CallerThreadSocketConnectionAcceptor;
using exasol::udf::v2::internal::ConnectionTimeout;
using exasol::udf::v2::internal::ConnectionType;
using exasol::udf::v2::internal::SocketConnection;
using exasol::udf::v2::socket::OwnedFileDescriptor;
using exasol::udf::v2::socket::Shutdown;
using exasol::udf::v2::socket::Socket;
using exasol::udf::v2::socket::SocketListener;
using exasol::udf::v2::test_utils::RecordingLoggingProvider;

TEST(ConnectionAcceptorTest, RejectsNullListener)
{
    ScopedAssertionFailureTerminator terminator{[] { throw AssertionTerminatorSignal{}; }};
    RecordingLoggingProvider logging_provider;
    EXPECT_THROW((CallerThreadSocketConnectionAcceptor(ConnectionType::Tcp, nullptr, nullptr,
                                                       nullptr, logging_provider)),
                 AssertionTerminatorSignal);
}

class FakeSocket final : public Socket
{
public:
    using Socket::read_some;
    using Socket::write_some;

    [[nodiscard]] int native_handle() const noexcept override
    {
        return -1;
    }

    [[nodiscard]] bool is_open() const noexcept override
    {
        return false;
    }

    void close() noexcept override
    {
        // The fake does not own a native resource.
    }

    [[noreturn]] [[nodiscard]] OwnedFileDescriptor release_native_handle() noexcept override
    {
        std::terminate();
    }

    void shutdown(const Shutdown how) override
    {
        static_cast<void>(how);
    }

    std::size_t read_some(const std::span<const std::span<std::byte>> buffers) override
    {
        static_cast<void>(buffers);
        return 0;
    }

    std::size_t write_some(const std::span<const std::span<const std::byte>> buffers) override
    {
        static_cast<void>(buffers);
        return 0;
    }
};

class FakeSocketListener final : public SocketListener
{
public:
    FakeSocketListener(std::unique_ptr<Socket> socket, int* destruction_count)
        : socket(std::move(socket)), destruction_count(destruction_count)
    {
    }

    ~FakeSocketListener() override
    {
        ++*this->destruction_count;
    }

    FakeSocketListener(const FakeSocketListener&)            = delete;
    FakeSocketListener& operator=(const FakeSocketListener&) = delete;
    FakeSocketListener(FakeSocketListener&&)                 = delete;
    FakeSocketListener& operator=(FakeSocketListener&&)      = delete;

    [[nodiscard]] int native_handle() const noexcept override
    {
        return 42;
    }

    [[nodiscard]] std::unique_ptr<Socket> accept_socket() override
    {
        if (this->on_accept)
        {
            this->on_accept();
        }
        return std::move(this->socket);
    }

    void set_on_accept(std::function<void()> callback)
    {
        this->on_accept = std::move(callback);
    }

private:
    std::unique_ptr<Socket> socket;
    int* destruction_count;
    std::function<void()> on_accept;
};

class FakeEpollRegistration final : public EpollRegistration
{
public:
    void modify(const EpollInterest interest, const std::uint64_t token) override
    {
        static_cast<void>(interest);
        static_cast<void>(token);
    }
};

class FakeEpollBase : public LinuxEpoll
{
public:
    [[nodiscard]] std::unique_ptr<EpollRegistration> add(const int file_descriptor,
                                                         const EpollInterest interest,
                                                         const std::uint64_t token) final
    {
        static_cast<void>(file_descriptor);
        static_cast<void>(interest);
        static_cast<void>(token);
        return std::make_unique<FakeEpollRegistration>();
    }

protected:
    static void ignore_timeout(const std::optional<std::chrono::milliseconds> timeout)
    {
        static_cast<void>(timeout);
    }
};

class FakeEpoll final : public FakeEpollBase
{
public:
    void wait(std::vector<EpollReadyEvent>& target,
              const std::optional<std::chrono::milliseconds> timeout) override
    {
        ignore_timeout(timeout);
        target = std::move(events);
    }

    void set_events(std::vector<EpollReadyEvent> ready_events)
    {
        events = std::move(ready_events);
    }

private:
    std::vector<EpollReadyEvent> events;
};

class FakeEventFd final : public EventFd
{
public:
    [[nodiscard]] int native_handle() const noexcept override
    {
        return 43;
    }

    std::uint64_t read_notification() override
    {
        return 1;
    }

    void write_notification() override
    {
        if (this->write_error.has_value())
        {
            throw std::system_error(std::make_error_code(this->write_error.value()));
        }
        ++write_count;
    }

    void set_write_error(const std::errc error)
    {
        this->write_error = error;
    }

    [[nodiscard]] int get_write_count() const noexcept
    {
        return write_count;
    }

private:
    int write_count = 0;
    std::optional<std::errc> write_error;
};

class BlockingEpoll final : public FakeEpollBase
{
public:
    void wait(std::vector<EpollReadyEvent>& target,
              const std::optional<std::chrono::milliseconds> timeout) override
    {
        ignore_timeout(timeout);
        std::unique_lock lock(this->mutex);
        this->waiting = true;
        this->state_changed.notify_all();
        this->state_changed.wait(lock, [this] { return this->shutdown_signalled; });
        target = {{.token = 1, .readable = true}};
    }

    void wait_until_waiting()
    {
        std::unique_lock lock(this->mutex);
        this->state_changed.wait(lock, [this] { return this->waiting; });
    }

    void signal_shutdown()
    {
        {
            std::lock_guard lock(this->mutex);
            this->shutdown_signalled = true;
        }
        this->state_changed.notify_all();
    }

private:
    std::condition_variable state_changed;
    std::mutex mutex;
    bool waiting            = false;
    bool shutdown_signalled = false;
};

class SignallingEventFd final : public EventFd
{
public:
    explicit SignallingEventFd(BlockingEpoll& epoll) : epoll(epoll)
    {
    }

    [[nodiscard]] int native_handle() const noexcept override
    {
        return 43;
    }

    std::uint64_t read_notification() override
    {
        return 1;
    }

    void write_notification() override
    {
        this->epoll.signal_shutdown();
    }

private:
    BlockingEpoll& epoll;
};

TEST(SocketConnectionTest, TransfersSocketOwnershipOnce)
{
    auto socket                   = std::make_unique<FakeSocket>();
    Socket* const expected_socket = socket.get();
    SocketConnection connection(ConnectionType::Tcp, std::move(socket));

    EXPECT_EQ(connection.get_type(), ConnectionType::Tcp);
    std::unique_ptr<Socket> transferred_socket = connection.take_socket();
    EXPECT_EQ(transferred_socket.get(), expected_socket);
    EXPECT_EQ(connection.take_socket(), nullptr);
}

TEST(SocketConnectionTest, RejectsMissingSocket)
{
    EXPECT_THROW(static_cast<void>(SocketConnection(ConnectionType::UnixDomainSocket, nullptr)),
                 std::invalid_argument);
}

TEST(CallerThreadSocketConnectionAcceptorTest, WrapsAcceptedSocketWithConfiguredConnectionType)
{
    RecordingLoggingProvider logging_provider;
    int destruction_count         = 0;
    auto socket                   = std::make_unique<FakeSocket>();
    Socket* const expected_socket = socket.get();
    auto epoll                    = std::make_unique<FakeEpoll>();
    epoll->set_events({{.token = 0, .readable = true}});
    auto event = std::make_unique<FakeEventFd>();
    CallerThreadSocketConnectionAcceptor acceptor(
        ConnectionType::Tcp,
        std::make_unique<FakeSocketListener>(std::move(socket), &destruction_count),
        std::move(epoll), std::move(event), logging_provider);

    std::unique_ptr<exasol::udf::v2::internal::Connection> connection =
        acceptor.get_next_connection(ConnectionTimeout{});

    ASSERT_NE(connection, nullptr);
    EXPECT_EQ(connection->get_type(), ConnectionType::Tcp);
    auto* socket_connection = dynamic_cast<SocketConnection*>(connection.get());
    ASSERT_NE(socket_connection, nullptr);
    std::unique_ptr<Socket> transferred_socket = socket_connection->take_socket();
    EXPECT_EQ(transferred_socket.get(), expected_socket);
    EXPECT_EQ(destruction_count, 0);
#ifndef NDEBUG
    EXPECT_NE(logging_provider.messages().find("get_next_connection"), std::string::npos);
#endif
}

TEST(CallerThreadSocketConnectionAcceptorTest, ShutdownSignalsButDoesNotDestroyListener)
{
    RecordingLoggingProvider logging_provider;
    int destruction_count                  = 0;
    auto event                             = std::make_unique<FakeEventFd>();
    const FakeEventFd* const event_pointer = event.get();
    {
        CallerThreadSocketConnectionAcceptor acceptor(
            ConnectionType::UnixDomainSocket,
            std::make_unique<FakeSocketListener>(nullptr, &destruction_count),
            std::make_unique<FakeEpoll>(), std::move(event), logging_provider);

        acceptor.shutdown();
        EXPECT_EQ(event_pointer->get_write_count(), 1);
        acceptor.shutdown();
        EXPECT_EQ(event_pointer->get_write_count(), 1);
        EXPECT_EQ(destruction_count, 0);
        EXPECT_EQ(acceptor.get_next_connection(ConnectionTimeout{}), nullptr);
    }
    EXPECT_EQ(destruction_count, 1);
}

TEST(CallerThreadSocketConnectionAcceptorTest, RejectsNullEpoll)
{
    ScopedAssertionFailureTerminator terminator{[] { throw AssertionTerminatorSignal{}; }};
    RecordingLoggingProvider logging_provider;
    int destruction_count = 0;
    EXPECT_THROW(
        (CallerThreadSocketConnectionAcceptor(
            ConnectionType::Tcp, std::make_unique<FakeSocketListener>(nullptr, &destruction_count),
            nullptr, std::make_unique<FakeEventFd>(), logging_provider)),
        AssertionTerminatorSignal);
}

TEST(CallerThreadSocketConnectionAcceptorTest, RejectsNullShutdownEvent)
{
    ScopedAssertionFailureTerminator terminator{[] { throw AssertionTerminatorSignal{}; }};
    RecordingLoggingProvider logging_provider;
    int destruction_count = 0;
    EXPECT_THROW(
        (CallerThreadSocketConnectionAcceptor(
            ConnectionType::Tcp, std::make_unique<FakeSocketListener>(nullptr, &destruction_count),
            std::make_unique<FakeEpoll>(), nullptr, logging_provider)),
        AssertionTerminatorSignal);
}

TEST(CallerThreadSocketConnectionAcceptorTest, TerminatesForMissingDependencies)
{
    RecordingLoggingProvider logging_provider;
    EXPECT_DEATH(
        {
            CallerThreadSocketConnectionAcceptor acceptor(ConnectionType::UnixDomainSocket, nullptr,
                                                          nullptr, nullptr, logging_provider);
            static_cast<void>(acceptor);
        },
        "  #1 ");
}

TEST(CallerThreadSocketConnectionAcceptorTest, ReturnsNoConnectionWhenEpollTimesOut)
{
    RecordingLoggingProvider logging_provider;
    int destruction_count = 0;
    CallerThreadSocketConnectionAcceptor acceptor(
        ConnectionType::UnixDomainSocket,
        std::make_unique<FakeSocketListener>(nullptr, &destruction_count),
        std::make_unique<FakeEpoll>(), std::make_unique<FakeEventFd>(), logging_provider);

    EXPECT_EQ(acceptor.get_next_connection(std::chrono::milliseconds(1)), nullptr);
}

TEST(CallerThreadSocketConnectionAcceptorTest, RejectsInvalidTimeouts)
{
    RecordingLoggingProvider logging_provider;
    int destruction_count = 0;
    CallerThreadSocketConnectionAcceptor acceptor(
        ConnectionType::UnixDomainSocket,
        std::make_unique<FakeSocketListener>(nullptr, &destruction_count),
        std::make_unique<FakeEpoll>(), std::make_unique<FakeEventFd>(), logging_provider);

    EXPECT_THROW(static_cast<void>(acceptor.get_next_connection(-std::chrono::milliseconds(1))),
                 std::invalid_argument);
    EXPECT_THROW(static_cast<void>(acceptor.get_next_connection(std::chrono::milliseconds(
                     static_cast<std::int64_t>(std::numeric_limits<int>::max()) + 1))),
                 std::invalid_argument);
}

TEST(CallerThreadSocketConnectionAcceptorTest, RejectsUnexpectedEpollEvents)
{
    RecordingLoggingProvider logging_provider;
    int destruction_count = 0;
    auto epoll            = std::make_unique<FakeEpoll>();
    epoll->set_events({{.token = 2, .readable = true}});
    CallerThreadSocketConnectionAcceptor acceptor(
        ConnectionType::UnixDomainSocket,
        std::make_unique<FakeSocketListener>(nullptr, &destruction_count), std::move(epoll),
        std::make_unique<FakeEventFd>(), logging_provider);

    EXPECT_THROW(static_cast<void>(acceptor.get_next_connection(ConnectionTimeout{})),
                 std::runtime_error);
}

TEST(CallerThreadSocketConnectionAcceptorTest, ReportsUnusableListenerEvents)
{
    RecordingLoggingProvider logging_provider;
    const std::array unusable_events{
        EpollReadyEvent{.token = 0},
        EpollReadyEvent{.token = 0, .readable = true, .error = true},
        EpollReadyEvent{.token = 0, .readable = true, .hangup = true},
        EpollReadyEvent{.token = 0, .readable = true, .peer_closed = true},
    };
    for (const EpollReadyEvent& event : unusable_events)
    {
        int destruction_count = 0;
        auto epoll            = std::make_unique<FakeEpoll>();
        epoll->set_events({event});
        CallerThreadSocketConnectionAcceptor acceptor(
            ConnectionType::UnixDomainSocket,
            std::make_unique<FakeSocketListener>(nullptr, &destruction_count), std::move(epoll),
            std::make_unique<FakeEventFd>(), logging_provider);

        EXPECT_THROW(static_cast<void>(acceptor.get_next_connection(ConnectionTimeout{})),
                     std::system_error);
    }
}

TEST(CallerThreadSocketConnectionAcceptorTest, DropsSocketAcceptedDuringShutdown)
{
    RecordingLoggingProvider logging_provider;
    int destruction_count = 0;
    auto listener =
        std::make_unique<FakeSocketListener>(std::make_unique<FakeSocket>(), &destruction_count);
    FakeSocketListener* const listener_pointer = listener.get();
    auto epoll                                 = std::make_unique<FakeEpoll>();
    epoll->set_events({{.token = 0, .readable = true}});
    CallerThreadSocketConnectionAcceptor acceptor(
        ConnectionType::UnixDomainSocket, std::move(listener), std::move(epoll),
        std::make_unique<FakeEventFd>(), logging_provider);
    listener_pointer->set_on_accept([&acceptor] { acceptor.shutdown(); });

    EXPECT_EQ(acceptor.get_next_connection(ConnectionTimeout{}), nullptr);
}

TEST(CallerThreadSocketConnectionAcceptorTest, SuppressesSaturatedShutdownNotification)
{
    RecordingLoggingProvider logging_provider;
    int destruction_count = 0;
    auto event            = std::make_unique<FakeEventFd>();
    event->set_write_error(std::errc::resource_unavailable_try_again);
    CallerThreadSocketConnectionAcceptor acceptor(
        ConnectionType::UnixDomainSocket,
        std::make_unique<FakeSocketListener>(nullptr, &destruction_count),
        std::make_unique<FakeEpoll>(), std::move(event), logging_provider);

    EXPECT_NO_THROW(acceptor.shutdown());
}

TEST(CallerThreadSocketConnectionAcceptorTest, PropagatesUnexpectedShutdownNotificationFailure)
{
    RecordingLoggingProvider logging_provider;
    int destruction_count = 0;
    auto event            = std::make_unique<FakeEventFd>();
    event->set_write_error(std::errc::io_error);
    CallerThreadSocketConnectionAcceptor acceptor(
        ConnectionType::UnixDomainSocket,
        std::make_unique<FakeSocketListener>(nullptr, &destruction_count),
        std::make_unique<FakeEpoll>(), std::move(event), logging_provider);

    EXPECT_THROW(acceptor.shutdown(), std::system_error);
}

TEST(CallerThreadSocketConnectionAcceptorTest, ShutdownWakesAnUnlimitedWait)
{
    RecordingLoggingProvider logging_provider;
    int destruction_count              = 0;
    auto epoll                         = std::make_unique<BlockingEpoll>();
    BlockingEpoll* const epoll_pointer = epoll.get();
    CallerThreadSocketConnectionAcceptor acceptor(
        ConnectionType::UnixDomainSocket,
        std::make_unique<FakeSocketListener>(nullptr, &destruction_count), std::move(epoll),
        std::make_unique<SignallingEventFd>(*epoll_pointer), logging_provider);

    std::promise<bool> connection_result;
    std::future<bool> waiting_connection = connection_result.get_future();
    std::jthread waiting_thread([&acceptor, &connection_result] {
        connection_result.set_value(acceptor.get_next_connection(ConnectionTimeout{}) == nullptr);
    });
    epoll_pointer->wait_until_waiting();

    acceptor.shutdown();

    waiting_thread.join();
    EXPECT_TRUE(waiting_connection.get());
}

} // namespace
