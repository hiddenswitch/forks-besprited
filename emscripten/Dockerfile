FROM emscripten/emsdk:4.0.23
RUN apt-get update && apt-get install --no-install-recommends -y pkg-config autoconf automake libtool python3-pip bison flex gperf ninja-build build-essential libtinyxml2-dev && rm -rf /var/lib/apt/lists/*
RUN pip3 install cmake==4.2.3
