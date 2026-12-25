#include "gateway/gateway.h"

#include <array>
#include <cerrno>
#include <cstdint>
#include <memory>
#include <poll.h>
#include <thread>

#include "check.h"

using namespace exchange::gateway;

// Checks level readiness, EOF and a session write after peer disconnect.
static void test_socket_pair() {
  int sockets[2];
  check(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sockets) == 0);
  const int poll_fd = ::epoll_create1(EPOLL_CLOEXEC);
  check(poll_fd >= 0);
  epoll_event event{};
  event.events = EPOLLIN | EPOLLRDHUP;
  event.data.fd = sockets[0];
  check(::epoll_ctl(poll_fd, EPOLL_CTL_ADD, sockets[0], &event) == 0);
  check(::epoll_wait(poll_fd, &event, 1, 0) == 0);
  check(::send(sockets[1], "x", 1, MSG_NOSIGNAL) == 1);
  for (int i = 0; i < 2; ++i) {
    check(::epoll_wait(poll_fd, &event, 1, 1000) == 1);
    check(event.data.fd == sockets[0] && (event.events & EPOLLIN));
  }
  check(::close(sockets[1]) == 0);
  check(::epoll_wait(poll_fd, &event, 1, 1000) == 1);
  check(event.events & (EPOLLHUP | EPOLLRDHUP));
  char byte{};
  check(::recv(sockets[0], &byte, 1, 0) == 1 && byte == 'x');
  check(::recv(sockets[0], &byte, 1, 0) == 0);

  auto queue = std::make_unique<InboundOrderQueue>();
  auto session = std::make_unique<Session>(sockets[0], *queue, nullptr, nullptr);
  auto header = protocol::make_header<protocol::HeartbeatMsg>(
      protocol::MSG_HEARTBEAT);
  session->send_message(&header);
  check(session->disconnect_requested());
  check(::close(sockets[0]) == 0);
  check(::close(poll_fd) == 0);
}

// Forces EAGAIN and verifies ordered retries across inline and pooled storage.
static void test_buffered_writes() {
  int sockets[2];
  check(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sockets) == 0);
  const int size = 16'384;
  check(::setsockopt(sockets[0], SOL_SOCKET, SO_SNDBUF, &size, sizeof(size)) == 0);
  std::array<std::uint8_t, SEND_BLOCK_PAYLOAD_BYTES> buffer{};
  while (::send(sockets[0], buffer.data(), buffer.size(), MSG_NOSIGNAL) > 0) {
  }
  check(errno == EAGAIN);

  auto queue = std::make_unique<InboundOrderQueue>();
  SendBufferBlockPool pool(2);
  auto session = std::make_unique<Session>(sockets[0], *queue, nullptr, nullptr,
                                           nullptr, nullptr, &pool);
  auto header = protocol::make_header<protocol::HeartbeatMsg>(
      protocol::MSG_HEARTBEAT);
  constexpr std::size_t count = SEND_BLOCK_PAYLOAD_BYTES / sizeof(header) + 1;
  for (std::size_t i = 0; i < count; ++i) {
    session->send_message(&header);
  }
  check(!session->disconnect_requested());
  check(session->flush_send_buffer() == SendFlushResult::WOULD_BLOCK);
  while (::recv(sockets[1], buffer.data(), buffer.size(), 0) > 0) {
  }
  check(errno == EAGAIN);
  check(session->flush_send_buffer() == SendFlushResult::FLUSHED);
  check(!session->has_pending_write());
  for (std::size_t i = 1; i <= count; ++i) {
    check(::recv(sockets[1], &header, sizeof(header), 0) == sizeof(header));
    check(header.sequence == i && header.msg_type == protocol::MSG_HEARTBEAT);
  }
  check(::close(sockets[0]) == 0);
  check(::close(sockets[1]) == 0);
}

// Runs the real gateway on loopback and checks a pre-login rejection.
static void test_gateway() {
  auto gateway = std::make_unique<Gateway>();
  check(gateway->start(0));
  std::jthread worker(&Gateway::run, gateway.get());
  const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
  check(fd >= 0);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = htons(gateway->listening_port());
  check(::connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) ==
            0 ||
        errno == EINPROGRESS);
  pollfd client{fd, POLLOUT, 0};
  check(::poll(&client, 1, 2000) == 1);
  protocol::CancelOrderMsg request{
      .header = protocol::make_header<protocol::CancelOrderMsg>(
          protocol::MSG_CANCEL_ORDER, 1, 42),
      .order_id = 9,
      .symbol = {}};
  check(::send(fd, &request, sizeof(request), MSG_NOSIGNAL) == sizeof(request));
  check(::shutdown(fd, SHUT_WR) == 0);
  client.events = POLLIN;
  protocol::OrderRejectedMsg response{};
  auto *bytes = reinterpret_cast<unsigned char *>(&response);
  std::size_t received = 0;
  while (received < sizeof(response)) {
    check(::poll(&client, 1, 2000) == 1);
    const auto count = ::recv(fd, bytes + received, sizeof(response) - received, 0);
    check(count > 0);
    received += static_cast<std::size_t>(count);
  }
  check(response.header.msg_type == protocol::MSG_ORDER_REJECTED);
  check(response.header.client_request_id == 42);
  check(response.reason_domain == protocol::REJECT_DOMAIN_GATEWAY);
  check(response.reason_code == static_cast<std::uint16_t>(
                                    protocol::GatewayRejectReason::NOT_LOGGED_IN));
  check(::poll(&client, 1, 2000) == 1);
  check(::recv(fd, bytes, sizeof(response), 0) == 0);
  check(::close(fd) == 0);
  gateway->stop();
  worker.join();
  check(gateway->session_count() == 0);
}

// Runs the Linux socket and gateway checks.
int main() {
  test_socket_pair();
  test_buffered_writes();
  test_gateway();
}
