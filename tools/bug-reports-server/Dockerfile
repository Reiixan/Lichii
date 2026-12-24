# syntax=docker/dockerfile:1
FROM --platform=$BUILDPLATFORM golang:1.26-bookworm@sha256:dc40a13b61304647ed7e5d581d246b86413dfc29d63c6d018310feb93cd98fc0 AS build
ARG TARGETOS TARGETARCH
WORKDIR /src
COPY go.mod go.sum ./
RUN --mount=type=cache,target=/go/pkg/mod go mod download
COPY . ./
RUN --mount=type=cache,target=/go/pkg/mod --mount=type=cache,target=/root/.cache/go-build \
    CGO_ENABLED=0 GOOS=$TARGETOS GOARCH=$TARGETARCH go build -trimpath -ldflags="-s -w" -o /bugreports .

FROM scratch
COPY --from=build /etc/ssl/certs/ca-certificates.crt /etc/ssl/certs/ca-certificates.crt
COPY --from=build /bugreports /bugreports
USER 65532:65532
ENV BUGREPORTS_DATA_DIR=/data BUGREPORTS_UPLOAD_ADDR=0.0.0.0:8770 BUGREPORTS_DASHBOARD_ADDR=0.0.0.0:8780 GOMEMLIMIT=400MiB
EXPOSE 8770 8780
ENTRYPOINT ["/bugreports"]
CMD ["serve"]
