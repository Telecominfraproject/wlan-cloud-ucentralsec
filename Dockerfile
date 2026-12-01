ARG DEBIAN_VERSION=11.5-slim
ARG POCO_VERSION=poco-tip-v2
ARG CPPKAFKA_VERSION=tip-v1
ARG VALIJASON_VERSION=tip-v1

FROM debian:$DEBIAN_VERSION AS build-base

# Debian 11 (bullseye) is end-of-life; its packages now live on archive.debian.org.
RUN printf 'deb http://archive.debian.org/debian bullseye main\ndeb http://archive.debian.org/debian bullseye-updates main\ndeb http://archive.debian.org/debian-security bullseye-security main\n' > /etc/apt/sources.list

RUN apt-get update && apt-get install --no-install-recommends -y \
    make cmake ninja-build g++ git curl zip unzip pkg-config \
    libpq-dev libmariadb-dev libmariadbclient-dev-compat \
    librdkafka-dev libboost-all-dev libssl-dev \
    zlib1g-dev ca-certificates libcurl4-openssl-dev libfmt-dev

# vcpkg needs CMake >= 3.21 on arm64 (it uses its own CMake on x64); take it from backports.
RUN if [ "$(dpkg --print-architecture)" = "arm64" ]; then \
        echo 'deb http://archive.debian.org/debian bullseye-backports main' >> /etc/apt/sources.list && \
        apt-get update && apt-get install --no-install-recommends -y -t bullseye-backports cmake cmake-data; \
    fi

FROM build-base AS poco-build

ARG POCO_VERSION

ADD https://api.github.com/repos/Telecominfraproject/wlan-cloud-lib-poco/git/refs/tags/${POCO_VERSION} version.json
RUN git clone https://github.com/Telecominfraproject/wlan-cloud-lib-poco --branch ${POCO_VERSION} /poco

WORKDIR /poco
RUN mkdir cmake-build
WORKDIR cmake-build
RUN cmake ..
RUN cmake --build . --config Release -j8
RUN cmake --build . --target install

FROM build-base AS cppkafka-build

ARG CPPKAFKA_VERSION

ADD https://api.github.com/repos/Telecominfraproject/wlan-cloud-lib-cppkafka/git/refs/tags/${CPPKAFKA_VERSION} version.json
RUN git clone https://github.com/Telecominfraproject/wlan-cloud-lib-cppkafka --branch ${CPPKAFKA_VERSION} /cppkafka

WORKDIR /cppkafka
RUN mkdir cmake-build
WORKDIR cmake-build
RUN cmake ..
RUN cmake --build . --config Release -j8
RUN cmake --build . --target install

FROM build-base AS valijson-build

ARG VALIJASON_VERSION

ADD https://api.github.com/repos/Telecominfraproject/wlan-cloud-lib-valijson/git/refs/tags/${VALIJASON_VERSION} version.json
RUN git clone https://github.com/Telecominfraproject/wlan-cloud-lib-valijson --branch ${VALIJASON_VERSION} /valijson

WORKDIR /valijson
RUN mkdir cmake-build
WORKDIR cmake-build
RUN cmake ..
RUN cmake --build . --config Release -j8
RUN cmake --build . --target install

FROM build-base AS owsec-build

ADD overlays /owsec/overlays
ADD cmake /owsec/cmake
ARG VCPKG_VERSION=2022.11.14
# The vcpkg triplet follows the build architecture (x64-linux, or arm64-linux for native
# builds on e.g. Apple Silicon; vcpkg needs the system cmake/ninja there).
RUN if [ "$(dpkg --print-architecture)" = "arm64" ]; then \
        TRIPLET=arm64-linux; export VCPKG_FORCE_SYSTEM_BINARIES=1; \
    else \
        TRIPLET=x64-linux; \
    fi && \
    git clone --depth 1 --branch ${VCPKG_VERSION} https://github.com/microsoft/vcpkg && \
    ./vcpkg/bootstrap-vcpkg.sh && \
    mkdir /vcpkg/custom-triplets && \
    cp "$(find /vcpkg/triplets -name ${TRIPLET}.cmake | head -1)" /vcpkg/custom-triplets/${TRIPLET}.cmake && \
    sed -i 's/set(VCPKG_LIBRARY.*/set(VCPKG_LIBRARY_LINKAGE dynamic)/g' /vcpkg/custom-triplets/${TRIPLET}.cmake && \
    ./vcpkg/vcpkg install aws-sdk-cpp[sns]:${TRIPLET} json-schema-validator:${TRIPLET} --overlay-triplets=/vcpkg/custom-triplets --overlay-ports=/owsec/overlays && \
    cp -a /vcpkg/installed/${TRIPLET}/lib /vcpkg/installed-lib

# Sources are added after vcpkg so code changes don't rebuild the AWS SDK.
ADD CMakeLists.txt build /owsec/
ADD src /owsec/src
ADD .git /owsec/.git

COPY --from=poco-build /usr/local/include /usr/local/include
COPY --from=poco-build /usr/local/lib /usr/local/lib
COPY --from=cppkafka-build /usr/local/include /usr/local/include
COPY --from=cppkafka-build /usr/local/lib /usr/local/lib

WORKDIR /owsec
RUN mkdir cmake-build
WORKDIR /owsec/cmake-build
RUN if [ "$(dpkg --print-architecture)" = "arm64" ]; then TRIPLET=arm64-linux; else TRIPLET=x64-linux; fi && \
    cmake -DCMAKE_TOOLCHAIN_FILE=/vcpkg/scripts/buildsystems/vcpkg.cmake -DVCPKG_TARGET_TRIPLET=${TRIPLET} ..
RUN cmake --build . --config Release -j8

FROM debian:$DEBIAN_VERSION

ENV OWSEC_USER=owsec \
    OWSEC_ROOT=/owsec-data \
    OWSEC_CONFIG=/owsec-data

RUN useradd "$OWSEC_USER"

RUN mkdir /openwifi
RUN mkdir -p "$OWSEC_ROOT" "$OWSEC_CONFIG" && \
    chown "$OWSEC_USER": "$OWSEC_ROOT" "$OWSEC_CONFIG"

# Debian 11 (bullseye) is end-of-life; its packages now live on archive.debian.org.
RUN printf 'deb http://archive.debian.org/debian bullseye main\ndeb http://archive.debian.org/debian bullseye-updates main\ndeb http://archive.debian.org/debian-security bullseye-security main\n' > /etc/apt/sources.list

RUN apt-get update && apt-get install --no-install-recommends -y \
    librdkafka++1 gosu gettext ca-certificates bash jq curl wget \
    libmariadb-dev-compat libpq5 postgresql-client libfmt7

COPY readiness_check /readiness_check
COPY test_scripts/curl/cli /cli

COPY owsec.properties.tmpl /
COPY wwwassets /dist/wwwassets
COPY templates /dist/templates
COPY docker-entrypoint.sh /
COPY wait-for-postgres.sh /
RUN wget https://raw.githubusercontent.com/Telecominfraproject/wlan-cloud-ucentral-deploy/main/docker-compose/certs/restapi-ca.pem \
    -O /usr/local/share/ca-certificates/restapi-ca-selfsigned.crt

COPY --from=owsec-build /owsec/cmake-build/owsec /openwifi/owsec
COPY --from=owsec-build /vcpkg/installed-lib/ /usr/local/lib/
COPY --from=cppkafka-build /cppkafka/cmake-build/src/lib/ /usr/local/lib/
COPY --from=poco-build /poco/cmake-build/lib/ /usr/local/lib/
COPY --from=valijson-build /usr/local/include /usr/local/include

RUN ldconfig

EXPOSE 16001 17001 16101

ENTRYPOINT ["/docker-entrypoint.sh"]
CMD ["/openwifi/owsec"]
