# Docker, WebDAV and desktop integration

This checkout adds an optional Docker Engine VM, the official Linux Docker client on NexusOS, and native HTTPS WebDAV transfers. Stop existing VMs before rebuilding the kernel. Run the following from the NexusOS repository root on Windows.

```bat
build.bat x64 build
build.bat preview --build --engine --network --rar --plugins --open shell
```

The kernel build updates compiled artifacts in `arch/x86_64/out`. Preview uses a temporary overlay. A prepared desktop SDK, FAT32 desktop image, QEMU, Python 3.11+ and Python's `cryptography` package are needed. Allow about 7 GiB of available RAM for both guests plus host overhead. Closing the desktop discards preview changes. Docker volumes are also temporary unless you add `--engine-store NAME` for [persistent Engine storage](NATIVE_TOOLS.md). Only run trusted projects and images. All desktop users and processes that can read this preview's session credentials can control the companion.

## Containers

Try these in the opened NexusOS shell. The local image is assembled from BusyBox during boot.

```sh
docker version
docker run --rm --network none nexus-local /bin/busybox echo hello
docker ps -a
docker compose version
docker buildx version
```

Add `--project C:\Projects\demo` to the preview command to copy a trusted project to the desktop and to `/project` on the Docker VM. They are independent copies. No host directory stays mounted. For example, to read the companion copy from a container run

```sh
docker run --rm --network none -v /project:/work:ro nexus-local /bin/busybox ls /work
```

The desktop runs the official x86-64 Docker CLI. A separate disposable Linux VM runs Docker Engine 28.5.2, containerd and runc. Its API is forwarded to a random loopback-only host port. A new certificate authority and separate server and client certificates protect each session via [mutual TLS](https://docs.docker.com/engine/security/protect-access/). The host never exposes a plaintext Docker socket. The preview wrapper sets DOCKER_HOST and DOCKER_CERT_PATH for its own client. The guest clock must be within the session certificate validity window. The daemon and CLI share no filesystem.

The optional `--plugins` flag adds [Compose v2.40.3](https://github.com/docker/compose/releases/tag/v2.40.3) and [Buildx v0.29.1](https://github.com/docker/buildx/releases/tag/v0.29.1). Their pinned Linux binaries add about 145 MB. Use `network_mode: none` for offline Compose services. Run `build.bat containers --verify --plugins` to start an offline Compose job and inspect a local image built with Buildx.

Other launch modes include

- `build.bat containers --verify` boots a separate Linux VM offline, imports an image, runs and removes a container, checks volume creation and removal, then exits.
- `build.bat containers` opens the Linux VM's console. Type `exit` to end the session. It is offline unless started with `--network`.
- `build.bat preview --docker --network --open shell` stages the standalone client. Configure your own trusted Docker endpoint in this case.

The default data store is ephemeral VFS. Docker bridge and iptables management are disabled. Use `--network none` for isolated jobs. Network-enabled sessions allow the daemon to contact registries. Public pulls, published ports, Swarm, GPU passthrough and persistent volumes are outside current verification. There is no native dockerd on the NexusOS kernel.

The first use downloads SHA-256 pinned [Docker static binaries](https://docs.docker.com/engine/install/binaries/) and Alpine [linux-virt and busybox-static packages](https://dl-cdn.alpinelinux.org/alpine/v3.22/main/x86_64/) for x86-64. The cache is `arch/x86_64/out/engine-cache`, override it with NEXUS_ENGINE_CACHE. No host Docker service is installed. This is a development environment and updating those pins is a separate maintenance step.

## WebDAV

Use a trusted HTTPS WebDAV folder such as a Nextcloud files endpoint. Start the preview with `--network --open shell`. In Bash replace the example values with your account's actual WebDAV URL and username.

```sh
export NEXUS_DAV_URL='https://cloud.example.invalid/remote.php/dav/files/my-account/Documents/'
export NEXUS_DAV_USER='my-account'
/bin/aurora-app cloud push report.txt report.txt
/bin/aurora-app cloud pull restored.txt report.txt
```

The client prompts for an app password in the interactive terminal. Omit NEXUS_DAV_USER for a public folder. Do not put credentials in the URL. To trust your private CA, set NEXUS_DAV_CA to the path of its PEM file inside the guest. The client uses the desktop's libcurl, verifies HTTPS certificates and does not follow redirects. Enter an existing folder and one remote filename. The upload sends `If-None-Match: *` to prevent replacement on compliant servers. Downloads use a temporary file and refuse an existing destination. Download limit is 512 MiB.

These are explicit transfers. The backup tool's local-folder replication is separate. No provider has been signed into and no personal files were sent. A preview can read data on the guest base image. Use a dedicated copy for development.

## Reproduce the checks

```bat
python -I tests/test_nexus_cloud.py --engine --plugins
python -I tests/test_nexus_preview.py --disk DISPOSABLE_COPY.img --engine
python -I tests/test_aurora_archive.py
python -I tests/test_aurora_gestures.py
```

The cloud test creates a fresh ext4 image and an HTTPS server bound to host loopback. It tests certificate-backed transfers, authentication failure, existing file protection and binary integrity. With `--engine` the test also runs the official Docker CLI and launches a real container across both VMs. The desktop test needs a separate disposable image and enables guest networking only for its optional engine mode.
