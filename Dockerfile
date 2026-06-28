FROM ubuntu:22.04 as build

WORKDIR /build

RUN apt update && apt install -y cmake clang nlohmann-json3-dev zlib1g-dev

COPY *.h *.cpp *.txt ./
COPY third_party ./third_party

RUN cmake -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXE_LINKER_FLAGS="-static" . && make -j8

FROM scratch
COPY --from=build /build/hlpt /bin/hlpt
CMD ["/bin/hlpt", "solution_test", "8080", "/data/tasks.json", "/result/result.json.gz"]