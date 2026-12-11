#include "protocol/transport.h"
#include "rbc/control.grpc.pb.h"
#include <google/protobuf/util/json_util.h>
#include <iostream>

int main(int argc, char** argv) {
  try {
    std::string address = "127.0.0.1:9092", ca, token, file, begin, heartbeat, end;
    bool success = false;
    for (int i = 1; i < argc; ++i) {
      std::string flag = argv[i];
      if (flag == "--help") {
        std::cout << "rbc_admin (--observations FILE | --begin FILE | --heartbeat UUID | --end UUID) "
                     "[--success true|false] [--address HOST:PORT] [--tls-ca FILE] [--token-file FILE]\n";
        return 0;
      }
      if (++i == argc) throw std::runtime_error("missing flag value");
      if (flag == "--observations") file = argv[i];
      else if (flag == "--begin") begin = argv[i];
      else if (flag == "--heartbeat") heartbeat = argv[i];
      else if (flag == "--end") end = argv[i];
      else if (flag == "--success") {
        std::string value = argv[i];
        if (value != "true" && value != "false") throw std::runtime_error("success must be true or false");
        success = value == "true";
      }
      else if (flag == "--address") address = argv[i];
      else if (flag == "--tls-ca") ca = argv[i];
      else if (flag == "--token-file") token = rbc::ReadToken(argv[i]);
      else throw std::runtime_error("unknown flag: " + flag);
    }
    if (static_cast<int>(!file.empty()) + !begin.empty() + !heartbeat.empty() + !end.empty() != 1)
      throw std::runtime_error("choose exactly one command");
    if (ca.empty() && (!token.empty() || !address.starts_with("127.0.0.1:")))
      throw std::runtime_error("use --tls-ca outside unauthenticated loopback");
    rbc::control::ObservationReport report;
    google::protobuf::util::JsonParseOptions parse;
    parse.ignore_unknown_fields = true;
    if (!file.empty()) {
      const auto status = google::protobuf::util::JsonStringToMessage(rbc::ReadSecret(file, 8 * 1024 * 1024), &report, parse);
      if (!status.ok()) throw std::runtime_error("invalid observation report: " + status.ToString());
    }
    std::shared_ptr<grpc::ChannelCredentials> credentials = grpc::InsecureChannelCredentials();
    if (!ca.empty()) { grpc::SslCredentialsOptions ssl; ssl.pem_root_certs = rbc::ReadSecret(ca); credentials = grpc::SslCredentials(ssl); }
    auto stub = rbc::control::Control::NewStub(grpc::CreateChannel(address, credentials));
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(10));
    if (!token.empty()) context.AddMetadata("authorization", "Bearer " + token);
    if (file.empty()) {
      rbc::control::RunReply reply;
      grpc::Status status;
      if (!begin.empty()) {
        rbc::control::BeginRunRequest request;
        auto parsed = google::protobuf::util::JsonStringToMessage(rbc::ReadSecret(begin, 65536), &request);
        if (!parsed.ok()) throw std::runtime_error("invalid BeginRun request: " + parsed.ToString());
        status = stub->BeginRun(&context, request, &reply);
      } else if (!heartbeat.empty()) {
        rbc::control::RunRequest request; request.set_run_id(heartbeat);
        status = stub->HeartbeatRun(&context, request, &reply);
      } else {
        rbc::control::EndRunRequest request; request.set_run_id(end); request.set_success(success);
        status = stub->EndRun(&context, request, &reply);
      }
      if (!status.ok()) throw std::runtime_error(status.error_message());
      std::string json;
      auto converted = google::protobuf::util::MessageToJsonString(reply, &json);
      if (!converted.ok()) throw std::runtime_error("cannot serialize run reply");
      std::cout << json << '\n'; return 0;
    }
    rbc::control::ObservationReply reply;
    auto result = stub->SubmitObservations(&context, report, &reply);
    if (!result.ok()) throw std::runtime_error(result.error_message());
    std::cout << "accepted=" << reply.accepted() << " duplicate=" << reply.duplicate()
              << " missing=" << reply.missing() << '\n';
    return reply.missing() ? 2 : 0;
  } catch (const std::exception& error) { std::cerr << "rbc_admin: " << error.what() << '\n'; return 1; }
}
