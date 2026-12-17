FROM kathara/p4

RUN mkdir -p /ns3

WORKDIR /ns3

ENV DEBIAN_FRONTEND="noninteractive"
RUN apt update && apt install -y gdb cmake build-essential libboost-thread-dev libgmp-dev libthrift-dev thrift-compiler

# COPY ns-3.46.1 /ns3/ns-3.46.1

# RUN cd ns-3.46.1 && \
#     CXXFLAGS="-W -Wall -g" ./ns3 configure --enable-examples --enable-mtp && \
#     ./ns3 build

RUN apt clean && \
    rm -rf /tmp/* /var/lib/apt/lists/* /var/tmp/*

# RUN chmod +x /ns3/ns-3.46.1/src/p4-switch/helper/run_bmv2_CLI

RUN python3 -m pip install matplotlib sortedcontainers --break-system-package

ENV PATH="$PATH:/ns3/ns-3.46.1/src/p4-switch/helper"

VOLUME /ns3/assets

WORKDIR /ns3/ns-3.46.1