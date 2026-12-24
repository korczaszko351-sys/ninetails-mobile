// rilbridged.cc — host ↔ ARCVM RIL bridge.
#include <arpa/inet.h>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <linux/vm_sockets.h>
#include <sys/socket.h>
#include <unistd.h>

#include "qmi_backend.h"
#include "rilbridge.pb.h"

namespace aerophone::telephony {
namespace {
constexpr uint32_t kDefaultVsockPort = 5000;
constexpr const char* kDefaultModem = "/dev/qmi0";
constexpr const char* kDefaultBackend = "qmi";
constexpr uint32_t kProtocolVersion = 1;
constexpr size_t kMaxFrame = 1u << 20;

int64_t NowMs() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

bool WriteAll(int fd, const void* src, size_t size) {
  const auto* p = static_cast<const char*>(src);
  size_t sent = 0;
  while (sent < size) {
    ssize_t n = ::send(fd, p + sent, size - sent, MSG_NOSIGNAL);
    if (n <= 0) return false;
    sent += static_cast<size_t>(n);
  }
  return true;
}

bool ReadAll(int fd, void* dst, size_t size) {
  auto* p = static_cast<char*>(dst);
  size_t received = 0;
  while (received < size) {
    ssize_t n = ::recv(fd, p + received, size - received, 0);
    if (n <= 0) return false;
    received += static_cast<size_t>(n);
  }
  return true;
}

bool WriteFrame(int fd, const Envelope& env) {
  std::string payload;
  if (!env.SerializeToString(&payload) || payload.empty() ||
      payload.size() > kMaxFrame) return false;
  const uint32_t length = htonl(static_cast<uint32_t>(payload.size()));
  return WriteAll(fd, &length, sizeof(length)) &&
         WriteAll(fd, payload.data(), payload.size());
}

bool ReadFrame(int fd, Envelope* env) {
  uint32_t length_be = 0;
  if (env == nullptr || !ReadAll(fd, &length_be, sizeof(length_be))) return false;
  const uint32_t length = ntohl(length_be);
  if (length == 0 || length > kMaxFrame) return false;
  std::string payload(length, '\0');
  return ReadAll(fd, payload.data(), payload.size()) &&
         env->ParseFromString(payload);
}

Envelope MakeError(const Envelope& req, Error::Code code,
                   const std::string& message) {
  Envelope reply;
  reply.set_protocol_version(kProtocolVersion);
  reply.set_request_id(req.request_id());
  reply.set_client_id(req.client_id());
  reply.set_timestamp_ms(NowMs());
  auto* error = reply.mutable_error();
  error->set_request_id(req.request_id());
  error->set_code(code);
  error->set_message(message);
  error->set_retryable(false);
  return reply;
}

Envelope MakeResponse(const Envelope& req, const std::string& data) {
  Envelope reply;
  reply.set_protocol_version(kProtocolVersion);
  reply.set_request_id(req.request_id());
  reply.set_client_id(req.client_id());
  reply.set_timestamp_ms(NowMs());
  auto* response = reply.mutable_response();
  response->set_request_id(req.request_id());
  response->set_success(true);
  response->set_data(data);
  return reply;
}

// Dispatches only request payloads. The current QMI/MBIM implementations are
// intentionally unavailable until a real transport is integrated.
Error::Code DispatchRequest(ModemBackend* backend, const Envelope& req,
                            std::string* data) {
  int32_t numeric_result = -1;
  std::string text_result;
  SignalUpdateEvent signal;
  std::vector<std::string> networks;
  data->clear();

  if (req.has_dial()) {
    const auto code = backend->Dial(req.dial(), &numeric_result);
    if (code == Error::OK) *data = std::to_string(numeric_result);
    return code;
  }
  if (req.has_answer()) return backend->Answer(req.answer());
  if (req.has_hangup()) return backend->Hangup(req.hangup());
  if (req.has_send_sms()) {
    const auto code = backend->SendSms(req.send_sms(), &numeric_result);
    if (code == Error::OK) *data = std::to_string(numeric_result);
    return code;
  }
  if (req.has_send_ussd()) {
    const auto code = backend->SendUssd(req.send_ussd(), &text_result);
    if (code == Error::OK) *data = text_result;
    return code;
  }
  if (req.has_set_radio_state())
    return backend->SetRadioState(req.set_radio_state());
  if (req.has_data_call()) return backend->DataCall(req.data_call());
  if (req.has_sim()) {
    const auto code = backend->SimOp(req.sim(), &text_result);
    if (code == Error::OK) *data = text_result;
    return code;
  }
  if (req.has_signal_query()) {
    const auto code = backend->QuerySignal(req.signal_query(), &signal);
    if (code == Error::OK && !signal.SerializeToString(data))
      return Error::INTERNAL;
    return code;
  }
  if (req.has_network_scan()) {
    const auto code = backend->ScanNetworks(req.network_scan(), &networks);
    if (code == Error::OK) {
      for (size_t i = 0; i < networks.size(); ++i) {
        if (i != 0) data->push_back('\n');
        data->append(networks[i]);
      }
    }
    return code;
  }
  return Error::NOT_SUPPORTED;
}

int ListenVsock(uint32_t port) {
  int fd = ::socket(AF_VSOCK, SOCK_STREAM, 0);
  if (fd < 0) {
    std::fprintf(stderr, "rilbridged: socket(AF_VSOCK) nie powiodło się\n");
    return -1;
  }
  int one = 1;
  (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  sockaddr_vm addr{};
  addr.svm_family = AF_VSOCK;
  addr.svm_cid = VMADDR_CID_ANY;
  addr.svm_port = port;
  if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0 ||
      ::listen(fd, 4) < 0) {
    std::fprintf(stderr, "rilbridged: bind/listen na vsock:%u nie powiodło się\n", port);
    ::close(fd);
    return -1;
  }
  return fd;
}

class ClientSession {
 public:
  ClientSession(int fd, ModemBackend* backend) : fd_(fd), backend_(backend) {}
  ~ClientSession() { if (fd_ >= 0) ::close(fd_); }

  void Run() {
    backend_->SetEventCallback([this](const Envelope& event) {
      std::lock_guard<std::mutex> lock(write_mutex_);
      if (fd_ >= 0) (void)WriteFrame(fd_, event);
    });

    Envelope request;
    while (ReadFrame(fd_, &request)) {
      if (request.protocol_version() != kProtocolVersion) {
        std::lock_guard<std::mutex> lock(write_mutex_);
        (void)WriteFrame(fd_, MakeError(request, Error::INVALID_ARGUMENT,
                                        "niezgodna wersja protokołu"));
        break;
      }
      if (request.has_heartbeat()) {
        Envelope reply;
        reply.set_protocol_version(kProtocolVersion);
        reply.set_request_id(request.request_id());
        reply.set_client_id(request.client_id());
        reply.set_timestamp_ms(NowMs());
        reply.mutable_heartbeat()->set_uptime_ms(NowMs());
        std::lock_guard<std::mutex> lock(write_mutex_);
        if (!WriteFrame(fd_, reply)) break;
        continue;
      }

      std::string data;
      const Error::Code result = DispatchRequest(backend_, request, &data);
      Envelope reply = result == Error::OK
          ? MakeResponse(request, data)
          : MakeError(request, result, "operacja modemu nie powiodła się");
      std::lock_guard<std::mutex> lock(write_mutex_);
      if (!WriteFrame(fd_, reply)) break;
    }
    backend_->SetEventCallback({});
  }

 private:
  int fd_;
  ModemBackend* backend_;
  std::mutex write_mutex_;
};

void PrintHelp() {
  std::printf("rilbridged — most RIL host↔ARCVM\n");
  std::printf("  --port N       port vsock (domyślnie %u)\n", kDefaultVsockPort);
  std::printf("  --modem PATH   urządzenie modemu (domyślnie %s)\n", kDefaultModem);
  std::printf("  --backend NAME qmi|mbim (domyślnie %s)\n", kDefaultBackend);
}
}  // namespace
}  // namespace aerophone::telephony

int main(int argc, char** argv) {
  using namespace aerophone::telephony;
  uint32_t port = 5000;
  std::string modem = "/dev/qmi0";
  std::string backend_name = "qmi";

  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--help" || arg == "-h") {
      PrintHelp();
      return 0;
    }
    if (arg == "--port" && i + 1 < argc) {
      port = static_cast<uint32_t>(std::stoul(argv[++i]));
      continue;
    }
    if (arg == "--modem" && i + 1 < argc) {
      modem = argv[++i];
      continue;
    }
    if (arg == "--backend" && i + 1 < argc) {
      backend_name = argv[++i];
      continue;
    }
    std::fprintf(stderr, "rilbridged: nieznany argument: %s\n", arg.c_str());
    PrintHelp();
    return 2;
  }

  std::unique_ptr<ModemBackend> backend = CreateBackend(backend_name);
  if (!backend) {
    std::fprintf(stderr, "rilbridged: nieznany backend: %s\n", backend_name.c_str());
    return 2;
  }
  if (!backend->Open(modem)) {
    const std::string state = backend->StateString();
    std::fprintf(stderr, "rilbridged: modem %s niedostępny (backend %s, stan %s)\n",
                 modem.c_str(), backend_name.c_str(), state.c_str());
    return 1;
  }

  const int listen_fd = ListenVsock(port);
  if (listen_fd < 0) {
    backend->Close();
    return 1;
  }

  std::printf("rilbridged: nasłuch na vsock:%u (protokół v%u)\n",
              port, kProtocolVersion);
  // One callback is exposed by ModemBackend, so sessions are serialized until
  // the backend contract supports multiple independent event subscribers.
  for (;;) {
    const int client_fd = ::accept(listen_fd, nullptr, nullptr);
    if (client_fd < 0) {
      std::fprintf(stderr, "rilbridged: accept nie powiodło się\n");
      break;
    }
    ClientSession session(client_fd, backend.get());
    session.Run();
  }
  ::close(listen_fd);
  backend->Close();
  return 0;
}
