const std = @import("std");
const Io = std.Io;

// Fetches several files at once. When one fails, the others stop.
fn fetch(io: Io, port: u16, name: []const u8) !void {
    const addr: Io.net.IpAddress = try .parse("127.0.0.1", port);
    const c = try addr.connect(io, .{ .mode = .stream });
    defer c.close(io);
    var w = c.writer(io, &.{});
    w.interface.print("{s}\n", .{name}) catch return w.err.?;

    var path: [256]u8 = undefined;
    const out = try Io.Dir.cwd().createFile(io, try std.fmt.bufPrint(&path, "{s}.got", .{name}), .{});
    defer out.close(io);
    var buf: [65536]u8 = undefined;
    var file = out.writer(io, &buf);
    var r = c.reader(io, &.{});
    const n = r.interface.streamRemaining(&file.interface) catch |e| switch (e) {
        error.ReadFailed => return r.err.?,
        error.WriteFailed => return file.err.?,
    };
    file.interface.flush() catch return file.err.?;
    if (n == 0) return error.FileNotFound;
}

fn fetchAll(io: Io, gpa: std.mem.Allocator, port: u16, names: []const [:0]const u8) !void {
    const Done = union(enum) { file: @typeInfo(@TypeOf(fetch)).@"fn".return_type.? };
    const results = try gpa.alloc(Done, names.len);
    defer gpa.free(results);
    var all: Io.Select(Done) = .init(io, results);
    defer all.cancelDiscard();
    for (names) |name| try all.concurrent(.file, fetch, .{ io, port, name });
    for (names) |_| try (try all.await()).file;
}

pub fn main(init: std.process.Init) !void {
    const a = try init.minimal.args.toSlice(init.arena.allocator());
    fetchAll(init.io, init.gpa, try std.fmt.parseInt(u16, a[1], 10), a[2..]) catch |e| {
        std.debug.print("failed: {t}\n", .{e});
        std.process.exit(1);
    };
    std.debug.print("all\n", .{});
}
