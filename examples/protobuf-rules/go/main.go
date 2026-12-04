// Command hello implements the Greeter service in Go and calls it
// directly, without a server.
package main

import (
	"context"
	"fmt"
	"os"

	"google.golang.org/protobuf/proto"

	"example.com/greeter/pb"
)

type greeter struct {
	pb.UnimplementedGreeterServer
}

func (greeter) SayHello(_ context.Context, req *pb.HelloRequest) (*pb.HelloReply, error) {
	p := req.GetPerson()
	return &pb.HelloReply{Message: fmt.Sprintf("Hello, %s! (visit %d)", p.GetName(), p.GetVisits())}, nil
}

func main() {
	name := "world"
	if len(os.Args) > 1 {
		name = os.Args[1]
	}
	wire, err := proto.Marshal(&pb.HelloRequest{Person: &pb.Person{Name: name, Visits: 3}})
	if err != nil {
		panic(err)
	}
	var req pb.HelloRequest
	if err := proto.Unmarshal(wire, &req); err != nil {
		panic(err)
	}
	reply, err := greeter{}.SayHello(context.Background(), &req)
	if err != nil {
		panic(err)
	}
	fmt.Printf("%s: %d bytes on the wire\n%s\n", pb.Greeter_ServiceDesc.ServiceName, len(wire), reply.GetMessage())
}
