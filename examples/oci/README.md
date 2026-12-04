# oci: pull, build and push an image, and run a program inside it

Jolt pulls, builds and pushes container images itself, without Docker or
any container runtime.

- `busybox` (`images/`) pulls busybox 1.37 from Docker Hub with
  `rule.oci.pull` (DOCKER-002), pinned by the digest of its image index;
  the job picks the image of the configuration's platform, `linux/amd64`,
  and publishes it as an OCI image archive under the name `busybox:1.37`.
- `app.image` (`app/`) builds an image from `app/Dockerfile` with
  `rule.oci.build` (DOCKER-001): `FROM busybox:1.37` names the image of
  its dependency `busybox`, `COPY` adds `motd.txt` from the recipe's
  directory, and `ENV`, `LABEL` and `CMD` set its configuration. Jolt
  writes the layer and the configuration directly, with every time 0, so
  the same inputs give an image of the same digest on any machine.
- `app.release` builds the same image and pushes it with `rule.oci.push`
  (DOCKER-003) in one task: after an unassigned `rule.oci.build`, the push
  pushes the task's own image, under its tag
  `localhost:5443/jolt-example/app:1.0`. A push job is never found in a
  cache: it runs in every build that requests the task.
- `hello` (`hello/`) is a C++ program linked statically, built as usual.
  `hello.in_image` runs it inside the image of `app.image`: it pins its
  configuration with `use config.in-image`, a configuration whose
  `root = task app.image@linux-amd64-gcc` makes the image's root file
  system `/` for its jobs (SANDBOX-008). Its rule, `rule.run.hello`
  (`rules/run.rules`), runs `hello` as a tool, with the image's `sh`, and
  keeps what it prints, followed by the image's `/etc/motd`, in its
  artifact `report`.

```sh
cd examples/oci
jolt build                                              # builds default: app.image and hello.in_image
cat .jolt/out/in-image/hello.in_image/report/hello.txt
```

```text
$ jolt build
succeeded busybox@linux-amd64-gcc oci.pull busybox.oci.tar (1.6 s)
succeeded app.image@linux-amd64-gcc oci.build 0 (0.3 s)
succeeded hello@linux-amd64-gcc cxx.compile main.cpp.o (0.3 s)
succeeded hello@linux-amd64-gcc cxx.link hello (0.2 s)
succeeded hello.in_image@in-image job hello.txt (0.0 s)
build succeeded in 4.3 s
$ cat .jolt/out/in-image/hello.in_image/report/hello.txt
hello from an image with /bin/busybox
This image was assembled by Jolt from app/Dockerfile.
```

`.jolt/out/linux-amd64-gcc/app.image/image/` holds the image,
`app.image.oci.tar`, and `app.image.digest`, the digest of its manifest.

The pull needs outbound HTTPS to Docker Hub (`registry-1.docker.io`); it
is cached by the image and digest, so later builds send no request.

## Pushing

`jolt build app.release` needs a registry at `localhost:5443` that speaks
HTTPS with a certificate Jolt trusts: Jolt talks to registries over HTTPS
only. One way, with Docker and OpenSSL, run from a directory of your own:

```sh
openssl req -x509 -newkey rsa:2048 -nodes -keyout key.pem -out cert.pem -days 7 \
  -subj "/CN=localhost" -addext "subjectAltName=DNS:localhost,IP:127.0.0.1"
docker run -d --name jolt-example-registry -p 127.0.0.1:5443:5443 -v "$PWD:/certs:ro" \
  -e REGISTRY_HTTP_ADDR=0.0.0.0:5443 \
  -e REGISTRY_HTTP_TLS_CERTIFICATE=/certs/cert.pem -e REGISTRY_HTTP_TLS_KEY=/certs/key.pem registry:2
cat /etc/ssl/certs/ca-certificates.crt cert.pem > bundle.pem
```

Then point `SSL_CERT_FILE` at the bundle, so that Jolt trusts the test
certificate as well as the public ones:

```text
$ SSL_CERT_FILE=$PWD/bundle.pem jolt build app.release
succeeded app.release@linux-amd64-gcc oci.build 0 (0.5 s)
succeeded app.release@linux-amd64-gcc oci.push app.release.oci.tar localhost:5443/jolt-example/app:1.0@sha256:a83256c68a96b877d8d4376abe03efb62732a5d23948f1b4f739f247ceac25eb (0.2 s)
build succeeded in 0.7 s
```

That registry asks for no credentials. For one that does, Jolt reads the
registry's `auths` entry in `$DOCKER_CONFIG/config.json`, or else
`~/.docker/config.json`, as `docker login` writes it without a credential
helper. To push elsewhere, change the tag in `app/jolt.build`, or set
`refs` in the push's use block.
