#include <grpcpp/grpcpp.h>

#include <iostream>
#include <string>

#include "greeter.grpc.pb.h"
#include "greeter.pb.h"

namespace {

class Greeter final : public greeter::Greeter::Service {
public:
    grpc::Status SayHello(grpc::ServerContext*, const greeter::HelloRequest* req, greeter::HelloReply* reply) override {
        reply->set_message("Hello, " + req->person().name() + "! (visit " + std::to_string(req->person().visits()) + ")");
        return grpc::Status::OK;
    }
};

}  // namespace

int main(int argc, char** argv) {
    greeter::HelloRequest req;
    req.mutable_person()->set_name(argc > 1 ? argv[1] : "world");
    req.mutable_person()->set_visits(3);
    std::string wire = req.SerializeAsString();

    greeter::HelloRequest decoded;
    decoded.ParseFromString(wire);
    greeter::HelloReply reply;
    Greeter service;
    grpc::ServerContext ctx;
    if (!service.SayHello(&ctx, &decoded, &reply).ok()) return 1;
    std::cout << greeter::Greeter::service_full_name() << ": " << wire.size() << " bytes on the wire\n" << reply.message() << "\n";
    return 0;
}
