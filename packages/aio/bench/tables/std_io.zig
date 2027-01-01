//! What the README's tables hold against `aio`: an echo server and reads and writes of a file, on Zig's own `std.Io`.
//!
//!   std_io echo threaded|evented PORT CORES
//!   std_io file threaded|evented read|write TASKS DIRECT PATH MS
//!
//! Zig has an `evented` that compiles on Linux only from 0.18.0-dev on. That one has no sockets yet: an ordinary thread takes the clients, and a task
//! reads and writes its connection as it does a file.
const std = @import("std");
const Io = std.Io;
const linux = std.os.linux;
const Evented = if (@import("builtin").zig_version.minor < 18) void else Io.Evented;

/// A copy of 4 KB for each client, as the other servers have it.
fn echoStream(io: Io, stream: Io.net.Stream) Io.Cancelable!void {
    defer stream.close(io);
    var buf: [4096]u8 = undefined;
    var r = stream.reader(io, &buf);
    var w = stream.writer(io, &.{});
    while (r.interface.peekGreedy(1)) |data| {
        w.interface.writeAll(data) catch return;
        r.interface.toss(data.len);
    } else |_| {}
}

fn echoFile(io: Io, fd: linux.fd_t) Io.Cancelable!void {
    defer _ = linux.close(fd);
    const f: Io.File = .{ .handle = fd, .flags = .{ .nonblocking = false } };
    var buf: [4096]u8 = undefined;
    while (true) {
        const n = f.readStreaming(io, &.{&buf}) catch return;
        f.writeStreamingAll(io, buf[0..n]) catch return;
    }
}

fn must(rc: usize) usize {
    if (linux.errno(rc) != .SUCCESS) std.process.exit(3);
    return rc;
}

/// Takes the clients of `evented`, and hands each on through the pipe.
fn door(port: u16, pipe: linux.fd_t) void {
    const l: linux.fd_t = @intCast(must(linux.socket(linux.AF.INET, linux.SOCK.STREAM, 0)));
    const one: u32 = 1;
    _ = must(linux.setsockopt(l, linux.SOL.SOCKET, linux.SO.REUSEADDR, @ptrCast(&one), 4));
    const at: linux.sockaddr.in = .{ .port = std.mem.nativeToBig(u16, port), .addr = std.mem.nativeToBig(u32, 0x7f000001) };
    _ = must(linux.bind(l, @ptrCast(&at), @sizeOf(linux.sockaddr.in)));
    _ = must(linux.listen(l, 4096));
    while (true) {
        const c: linux.fd_t = @intCast(must(linux.accept4(l, null, null, 0)));
        _ = must(linux.setsockopt(c, linux.IPPROTO.TCP, linux.TCP.NODELAY, @ptrCast(&one), 4));
        _ = must(linux.write(pipe, @ptrCast(&c), 4));
    }
}

fn serve(io: Io, evented: bool, port: u16) !void {
    var tasks: Io.Group = .init;
    if (evented) {
        var pipe: [2]linux.fd_t = undefined;
        _ = must(linux.pipe2(&pipe, .{}));
        (try std.Thread.spawn(.{}, door, .{ port, pipe[1] })).detach();
        const clients: Io.File = .{ .handle = pipe[0], .flags = .{ .nonblocking = false } };
        while (true) {
            var fds: [64]linux.fd_t = undefined; // what is there, whole ones: each came with one `write`
            const n = try clients.readStreaming(io, &.{std.mem.sliceAsBytes(&fds)});
            for (fds[0 .. n / 4]) |fd| try tasks.concurrent(io, echoFile, .{ io, fd });
        }
    }
    const address: Io.net.IpAddress = .{ .ip4 = .loopback(port) };
    var server = try address.listen(io, .{ .kernel_backlog = 4096, .reuse_address = true });
    while (true) {
        const stream = try server.accept(io);
        const one: u32 = 1;
        _ = linux.setsockopt(stream.socket.handle, linux.IPPROTO.TCP, linux.TCP.NODELAY, @ptrCast(&one), 4);
        try tasks.concurrent(io, echoStream, .{ io, stream });
    }
}

const SIZE = 4096;
const Job = struct { file: Io.File, blocks: u64, writes: bool, until: i64, done: std.atomic.Value(u64) = .init(0) };

fn now() i64 {
    var t: linux.timespec = undefined;
    _ = linux.clock_gettime(.MONOTONIC, &t);
    return @as(i64, t.sec) * 1_000_000_000 + t.nsec;
}

/// 4 KB at random places until the time is over: it looks at the clock after each 8.
fn worker(io: Io, job: *Job, seed: u64) Io.Cancelable!void {
    var buf: [SIZE]u8 align(SIZE) = @splat(7);
    var x: u64 = 88172645463325252 +% seed *% 7919;
    var n: u64 = 0;
    while (now() < job.until) {
        for (0..8) |_| {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
            const at = (x % job.blocks) * SIZE;
            const got = if (job.writes)
                job.file.writePositional(io, &.{&buf}, at) catch std.process.exit(4)
            else
                job.file.readPositional(io, &.{&buf}, at) catch std.process.exit(4);
            if (got != SIZE) std.process.exit(5);
            n += 1;
        }
    }
    _ = job.done.fetchAdd(n, .monotonic);
}

fn files(io: Io, writes: bool, tasks: usize, direct: bool, path: [*:0]const u8, ms: i64) !void {
    const fd: linux.fd_t = @intCast(must(linux.open(path, .{ .ACCMODE = .RDWR, .DIRECT = direct }, 0)));
    const size = must(linux.lseek(fd, 0, linux.SEEK.END));
    const from = now();
    var job: Job = .{ .file = .{ .handle = fd, .flags = .{ .nonblocking = false } }, .blocks = size / SIZE, .writes = writes, .until = from + ms * 1_000_000 };
    var all: Io.Group = .init;
    for (0..tasks) |i| try all.concurrent(io, worker, .{ io, &job, i });
    try all.await(io);
    var line: [80]u8 = undefined;
    const said = std.fmt.bufPrint(&line, "ops {d} us {d}\n", .{ job.done.raw, @divTrunc(now() - from, 1000) }) catch unreachable;
    _ = must(linux.write(1, said.ptr, said.len));
}

pub fn main(init: std.process.Init) !void {
    var args = init.minimal.args.iterate();
    _ = args.skip();
    const what = args.next() orelse return error.Usage;
    const evented = std.mem.eql(u8, args.next() orelse return error.Usage, "evented");
    var v: [5][:0]const u8 = undefined;
    var n: usize = 0;
    while (args.next()) |a| : (n += 1) v[n] = a;
    const echo = std.mem.eql(u8, what, "echo");
    if (n != @as(usize, if (echo) 2 else 5)) return error.Usage;
    const cores = if (echo) try std.fmt.parseInt(usize, v[1], 10) else try std.Thread.getCpuCount();

    var threaded: Io.Threaded = undefined;
    var ev: Evented = undefined;
    const io = if (!evented) threads: {
        threaded = .init(init.gpa, .{ .concurrent_limit = .unlimited });
        break :threads threaded.io();
    } else if (Evented == void) return error.NoEvented else ring: {
        try ev.init(init.gpa, .{ .thread_limit = cores - 1 });
        break :ring ev.io();
    };
    if (echo) return serve(io, evented, try std.fmt.parseInt(u16, v[0], 10));
    return files(io, std.mem.eql(u8, v[0], "write"), try std.fmt.parseInt(usize, v[1], 10), v[2][0] == '1', v[3], try std.fmt.parseInt(i64, v[4], 10));
}
