//! Implements the service Greeter that tonic's generated code declares and
//! calls it directly, without a server or an async runtime.

use std::future::Future;
use std::pin::pin;
use std::task::{Context, Poll, Waker};

use tonic::{Request, Response, Status};

// prost writes one file per protobuf package, greeter.rs, which includes
// tonic's greeter.tonic.rs.
#[allow(dead_code)]
mod greeter {
    include!(concat!(env!("JOLT_GENERATED_DIR"), "/greeter.rs"));
}

use greeter::greeter_server::Greeter;
use greeter::{HelloReply, HelloRequest, Person};

struct Hello;

#[tonic::async_trait]
impl Greeter for Hello {
    async fn say_hello(&self, request: Request<HelloRequest>) -> Result<Response<HelloReply>, Status> {
        let person = request.into_inner().person.unwrap_or_default();
        Ok(Response::new(HelloReply { message: format!("Hello, {}! (visit {})", person.name, person.visits) }))
    }
}

// The future's output: say_hello awaits nothing, so the first poll is ready.
fn now<F: Future>(f: F) -> F::Output {
    match pin!(f).poll(&mut Context::from_waker(Waker::noop())) {
        Poll::Ready(v) => v,
        Poll::Pending => panic!("say_hello waited"),
    }
}

fn main() {
    let name = std::env::args().nth(1).unwrap_or_else(|| "world".to_string());
    let request = Request::new(HelloRequest { person: Some(Person { name, visits: 3 }) });
    let reply = now(Hello.say_hello(request)).expect("a reply").into_inner();
    println!("{}: {}", greeter::greeter_server::SERVICE_NAME, reply.message);
}
