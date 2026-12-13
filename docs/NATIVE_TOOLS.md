# Linux programs and container storage

## Run a small Linux image on the NexusOS kernel

The optional native runner starts a program directly inside a separate directory on the guest disk. It needs neither Docker Engine nor a Linux VM. It is intended for trusted command-line tools. It does not implement the Docker API or an OCI runtime.

```bat
build.bat preview --build --rootfs busybox --open shell
```

In the guest shell try

```sh
nexus-run /bin/busybox sh -c 'echo $$'
nexus-run /bin/busybox ls /
```

The shell runs as PID 1 in its new PID namespace. The parent relays its exit code. For an existing trusted guest directory, the underlying command is `/bin/aurora-app isolate --root /path/to/root /bin/app ARG`. Both paths must be absolute. The regular `isolate PROGRAM` command still shares files, PIDs and the environment.

Use `--rootfs C:\Images\tool.tar` instead of `--rootfs busybox` to load one small uncompressed Linux/amd64 Docker save archive or an exported filesystem. Specify the actual program manually. The importer applies layer whiteouts and checks layer digests for supported Docker save archives. Export archives must be trusted and contain no image metadata. Use a static executable such as a BusyBox build or include all needed libraries. The importer accepts regular files, skips empty directories and rejects links, special files, conflicting FAT names and unsafe paths. It is limited to 128 MiB and 4096 entries per archive, up to 32 layers. It does not reproduce POSIX modes or ownership. It does not run image entry points, commands or environment settings automatically.

The native runner uses new user, network, System V IPC and PID namespaces. It changes the root directory, closes inherited file descriptors above 2, uses a minimal environment, drops capabilities and sets no-new-privileges. The root tree is writable. There are no private mounts, cgroup resource controls, virtual device tree or automatic proc filesystem inside the root. Local sockets and standard I/O can still communicate outside the tree. Use a separate VM for untrusted programs. Avoid putting credentials or private documents in the image.

Use `build.bat workspace start dev --build --rootfs busybox` to retain the imported filesystem in a new desktop workspace. Imports apply at creation only.

## Native Docker verification

Run `build.bat containers --native --verify` from a built x64 checkout. The command starts a disposable offline NexusOS guest, installs the pinned Docker 28.5.2 binaries and BusyBox, and talks to dockerd on its local Unix socket. It requires the x64 toolchain, QEMU, the guest libc runtime and access to the cached packages or their download sites. The CLI also accepts `--kernel PATH` for a separate native boot image.

The test checks a private bind mount across three processes, a subreaper adopting an orphan, pipe metadata, stale device-controller descriptors, and access after dropping privileges. It then checks the Docker server version, lists containers, creates and removes a volume, imports BusyBox, creates and inspects a stopped container, exports its filesystem, and saves, deletes and reloads the image. It checks for a clean daemon shutdown. All changes are confined to a fresh temporary ext4 disk.

The [devices controller](https://docs.kernel.org/admin-guide/cgroup-v1/devices.html) is mounted at `/sys/fs/cgroup/devices`. It supports 64 groups including the root and 64 rule entries per group. Changes require CAP_SYS_ADMIN in the initial user namespace. Device open and mknod checks include ancestor restrictions. Unsupported partial wildcard removal returns an error. The private [mount namespace](https://man7.org/linux/man-pages/man2/unshare.2.html) implementation accepts a boot filesystem with built-in pseudo filesystems and permits private directory binds. It rejects cloning a view with active additional mounts and creating filesystem driver mounts inside a private view. [Child subreapers](https://man7.org/linux/man-pages/man2/PR_SET_CHILD_SUBREAPER.2const.html) adopt orphaned descendants in the same PID namespace.

### Package a project without running its code

```bat
build.bat containers --native --project C:\Examples\Demo --save C:\Examples\demo.tar
build.bat preview --rootfs C:\Examples\demo.tar --open shell
```

The first command imports the pinned BusyBox binary and a copy of the project into a new image called `local/nexus-project:latest`. Files go under `/workspace` as regular data files. The Docker image starts BusyBox sh by default when run with a compatible Docker installation. The host checks the saved Docker archive against each staged file and refuses to overwrite an existing destination. The second command uses the native directory runner. For example, run `nexus-run /bin/busybox ls /workspace` in the guest Shell. Use an explicit interpreter for scripts.

Use a dedicated directory with plain ASCII filenames, no private data, and at most 64 MiB across 2,048 entries. The preview filter skips hidden files, common key formats and dependency caches. It cannot detect every secret. No Dockerfile commands or project scripts run during packaging. The native image uses a local tag. Nothing is sent to a registry.

The native test is for trusted fixtures only. Starting a normal OCI workload, complete mount propagation, resource controllers, Docker networking and storage drivers beyond VFS remain outside its coverage. Use the companion mode below to run Docker workloads.

## Keep Docker Engine data between sessions

For the Docker CLI, Compose and Buildx use the [Linux companion](DESKTOP_SERVICES.md). Select an optional named data disk.

```bat
build.bat preview --engine --engine-store dev --plugins --network --open shell
build.bat containers --store dev --plugins
```

Run only one command at a time. The first attaches a Docker VM to a disposable NexusOS preview via mutual TLS. The second opens the standalone Linux engine shell. The same name refers to the same Docker images, containers and volumes. To test, create a file in a named volume, close the VM cleanly and read it on the next launch.

```sh
docker run --rm --network none -v sample:/data nexus-local /bin/busybox sh -c 'echo saved > /data/hello'
docker run --rm --network none -v sample:/data nexus-local /bin/busybox cat /data/hello
```

Each named disk is a sparse 4 GiB ext4 image in `NEXUS_DATA/engines/NAME/docker.ext4`. The companion uses VFS, so large builds may fill it quickly. Files outside the Docker store, project copies and preview desktop changes still disappear. Session keys rotate every launch. The Docker store is unencrypted and separate from desktop checkpoints. Back it up only when stopped. Exit from inside the guest and keep the launcher running until unmount completes. The default engine without a store remains temporary.

## Tests

```bat
python -I tests/test_nexus_rootfs.py
python -I tests/test_aurora_rootfs.py
python -I tests/test_nexus_engine_store.py
python -I tests/test_nexus_cloud.py --engine --plugins --folders
```
