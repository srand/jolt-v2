FROM busybox:1.37
COPY motd.txt /etc/motd
ENV GREETING="built by Jolt"
LABEL org.opencontainers.image.title="jolt-example-app"
CMD ["cat", "/etc/motd"]
