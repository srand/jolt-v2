# Jolt's container image (DIST-009, ADR-0024): the static jolt binary
# (ADR-0016), a bundle of trusted root certificates and the directories of
# its configuration and state, and nothing else: no shell, package manager
# or other program. The arguments a container is started with are jolt's:
# jolt scheduler, jolt cache serve, jolt worker or jolt token.
#
# Built by the task jolt.image of deploy/jolt.build with rule.oci.build,
# without a container runtime. Its context is a tree that task lays out:
# <os>-<arch>/jolt, jolt.cli's binary for each platform of the index;
# ca-certificates.crt, the bundle of jolt.ca_bundle; and base.tar and
# state.tar of this directory, which hold the directories /var, /var/lib
# and /etc/jolt, /var/lib/jolt (a build context can't hold an empty
# directory, and a COPY gives the directories it creates its owner).
FROM scratch
ARG TARGETOS
ARG TARGETARCH
COPY --chmod=0644 ca-certificates.crt /etc/ssl/certs/ca-certificates.crt
COPY --chmod=0755 ${TARGETOS}-${TARGETARCH}/jolt /usr/bin/jolt
ADD base.tar /
ADD --chown=65532:65532 state.tar /
USER 65532:65532
WORKDIR /
ENV PATH=/usr/bin
# The shared cache (CACHE-003) and the scheduler (DIST-004).
EXPOSE 9090/tcp 9091/tcp
ENTRYPOINT ["/usr/bin/jolt"]
