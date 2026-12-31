FROM ubuntu:focal

# Original container recipe by d.vedenko@audacityteam.org
LABEL org.opencontainers.image.source="https://github.com/sean-v8/oldassity"
LABEL description="A build environment to check the builds for the package maintainers"
LABEL version="3.0"

RUN apt-get update && apt-get install -y dos2unix

WORKDIR /oldassity

COPY ["dependencies.sh", "/oldassity/"]
# pkg-config is so broken
COPY ["pkgconfig/*", "/usr/local/lib/pkgconfig/"]

RUN dos2unix dependencies.sh && \
    find /usr/local/lib/pkgconfig/ -type f -print0 | xargs -0 dos2unix

RUN ["bash", "-ex", "dependencies.sh"]

COPY ["entrypoint.sh", "/oldassity/"]
RUN dos2unix entrypoint.sh

CMD ["bash", "-ex", "./entrypoint.sh"]
