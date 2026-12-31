// Tests of `pion_ffmpeg_avi.h`, a part of `pion_ffmpeg_test.c`. FFmpeg's decoder shows the `i`-th picture of a film of `make_undated`
// at `dated_us(i)`; the container says nothing of that, so the packets have to be told.

static int64_t dated_us(int i) { return (i + 2) * INT64_C(40000); }

// Each packet of the pictures says when its picture is shown, which is when FFmpeg shows it that is left alone with the film. None is shown
// before it is decoded, and the sound is as it was.
static void avi_is_dated(const char *film, int count) {
    static read_on_t packets[READ_ON], frames[READ_ON];
    static tc_seen_t s;
    const int n = read_on_all(film, 0, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, packets);
    const int m = read_on_all(film, 1, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, frames);
    int shown = 0, sum = 0;
    int64_t dts = -1;
    tc_see(film, &s);
    free(s.pcm);
    EQ(s.n, count);
    for (int i = 0; i < count; i++) { // no packet brings out the last ones, of which it says nothing
        s.us[i] = s.us[i] >= 0 ? s.us[i] : i == 0 ? 0 : s.us[i - 1] + 40000;
    }
    for (int k = 0; k < m; k++) { // the decoder takes the time of a packet along to its picture
        if (frames[k].info[1] == PION_FFMPEG_KIND_VIDEO) {
            CHECK(shown < count);
            EQ(frames[k].info[2], s.us[shown]);
            EQ(frames[k].info[3], s.us[shown]);
            shown++;
        }
    }
    EQ(shown, count);
    for (int k = 0; k < n; k++) {
        const int64_t *info = packets[k].info;
        if (info[1] == PION_FFMPEG_KIND_VIDEO) {
            int i = 0;
            CHECK(info[3] > dts && info[2] >= info[3]);
            dts = info[3];
            while (i < count && s.us[i] != info[2]) {
                i++;
            }
            CHECK(i < count);
            CHECK(i < count - 1 || info[4] == 40000); // no later one tells how long the last one is shown
            s.us[i] = -1; // each of them once
            sum++;
        }
    }
    EQ(sum, count);
}

// Wherever the reading begins, and whoever asks for a keyframe.
static void test_avi_dated(void) {
    char path[512], beside[512];
    make_frames_wh(at(beside, "beside.avi"), NAMES("avi\0\0mpeg4\0\0g=1\0pcm_s16le\0"), 4000000, FRAMES, 16, 16);
    for (int i = 0; i < 6; i++) {
        const int hevc = i % 2, count = hevc ? UNDATED_HEVCS : UNDATED;
        if (!takes(PLAIN, i, 5)) {
            continue;
        }
        make_undated(at(path, "dated.avi"), hevc, UNDATED_APART[i / 2], beside);
        avi_is_dated(path, count);
        avi_read_on(path);
        int64_t *keys = NULL, r = reader(path, 1, 0), info[16];
        EQ(pion_ffmpeg_keyframes(path, (int64_t)strlen(path), NULL, 0, 0, PION_FFMPEG_UNKNOWN, 0, &keys), count / 12);
        CHECK(r > 0);
        for (int k = 0; k < count / 12; k++) {
            uint8_t red[4];
            int grey = 0;
            EQ(keys[k], dated_us(12 * k));
            EQ(pion_ffmpeg_reader_seek_keyframe(r, keys[k]), 1);
            EQ(picture(r, info, &grey, red), 1);
            EQ(info[1], keys[k]);
        }
        EQ(pion_ffmpeg_reader_seek_keyframe(r, keys[count / 12 - 1] + 1000), 0);
        EQ(pion_ffmpeg_reader_close(r), 0);
        pion_ffmpeg_free(keys);
        CHECK(unlink(path) == 0);
    }
    CHECK(unlink(beside) == 0);
}

// Each of the `count` pictures, the first of which is shown at `first_us`, is found from each other one.
static void avi_is_sought(const char *film, int count, int64_t first_us) {
    int64_t straight = reader(film, 1, 1), r = reader(film, 1, 1), info[16];
    int grey[UNDATED];
    CHECK(straight > 0 && r > 0 && count <= UNDATED);
    for (int k = 0; k < count; k++) {
        grey[k] = grey_beside(straight, info);
        CHECK(k == 0 || grey[k] > grey[k - 1]);
        EQ(info[1], first_us + k * 40000);
        EQ(info[2], 40000);
    }
    for (int from = 0, i = 0; from < count; from++) {
        for (int to = count - 1; to >= from; to--, i++) {
            for (int n = 0; n < 2 && takes(PLAIN, i, 5); n++) { // there, and with the next one back
                const int k = n == 0 ? from : to;
                EQ(pion_ffmpeg_reader_seek(r, first_us + k * 40000), 0);
                EQ(grey_beside(r, info), grey[k]);
                EQ(info[1], first_us + k * 40000);
                EQ(info[2], 40000);
            }
        }
    }
    CHECK(pion_ffmpeg_reader_close(straight) == 0 && pion_ffmpeg_reader_close(r) == 0);
}

// With compressed sound beside them a jump begins some pictures before the keyframe. What the headers of those say is counted on from
// where the reading was before, so one of them can look as if it came too late. The pictures behind the keyframe must not wait for that.
static void test_avi_dated_jumps(void) {
    char path[512], beside[512];
    make_frames_wh(at(beside, "beside.avi"), NAMES("avi\0\0mpeg4\0\0g=1\0mp2\0"), 4000000, FRAMES, 16, 16);
    for (int hevc = 0; hevc < 2; hevc++) {
        if (!takes(PLAIN, hevc, 2)) {
            continue;
        }
        join_undated(at(path, "dated.avi"), 4 + hevc, 1, beside, (int[]){0, UNDATED_TURNED, 0, 0});
        avi_is_sought(path, UNDATED_TURNED, 40000); // one is still in the decoder when the first one comes
        CHECK(unlink(path) == 0);
    }
    CHECK(unlink(beside) == 0);
}

// In a copy the pictures from the `first`-th on, which the film shows at `first_us`, come one behind the other, `count` of them or
// more, as far from each other as in the film, and within `off_us` also as far from the sound.
static void avi_is_copied(const char *film, const char *copied, int first, int count, int64_t first_us, int64_t off_us) {
    static read_on_t all[READ_ON], some[READ_ON];
    static tc_seen_t s;
    tc_see(copied, &s);
    CHECK(s.n >= count);
    for (int k = 0; k < count; k++) {
        EQ(s.level[k], first + k);
        CHECK(llabs(s.us[k] - s.us[0] - 40000 * k) <= 1000);
    }
    const int64_t by = s.us[0] - first_us;
    int n = read_on_all(film, 0, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, all), heard = 0;
    int m = read_on_all(copied, 0, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, some);
    for (int k = 0; k < m; k++) {
        if (some[k].info[1] == PION_FFMPEG_KIND_AUDIO) {
            int i = 0;
            while (i < n && (all[i].info[1] != PION_FFMPEG_KIND_AUDIO || all[i].crc != some[k].crc)) {
                i++;
            }
            CHECK(i < n && llabs(some[k].info[2] - all[i].info[2] - by) <= off_us);
            heard++;
        }
    }
    CHECK(heard > (s.audios == 0 ? -1 : count));
    free(s.pcm);
}

// The remuxer and the transcoder write down when each picture is shown. A cut begins with the last keyframe that is shown by then,
// which here is every twelfth picture, and the sound goes along with that. The transcoder moves a stream by whole ticks, as the
// `ffmpeg` command does, and one of MP2 in an AVI is a packet of 24 ms.
static void test_avi_dated_copies(void) {
    static const struct {
        const char *names;
        int64_t len;
        const char *out;
        int64_t tick_us;
    } kinds[] = {
        {NAMES("avi\0\0mpeg4\0\0g=1\0mp2\0"), "copied.mkv", 24000},
        {NAMES("avi\0\0mpeg4\0\0g=1\0mp2\0"), "copied.mp4", 24000},
        {NAMES("avi\0\0mpeg4\0\0g=1\0pcm_s16le\0"), "copied.mkv", 0},
    };
    static const int cuts[][2] = {{0, 36}, {0, 9}, {5, 20}, {13, 30}, {20, 33}, {24, 27}};
    char path[512], beside[512], out[512];
    int beside_kind = -1;
    for (int i = 0; i < 6; i++) {
        int any_k = 0;
        for (int k = 0; k < 6; k++) {
            any_k |= takes(PLAIN, i * 6 + k, 5);
        }
        if (!any_k) {
            continue;
        }
        if (beside_kind != i / 2) {
            if (beside_kind >= 0) {
                CHECK(unlink(beside) == 0);
            }
            make_frames_wh(at(beside, "beside.avi"), kinds[i / 2].names, kinds[i / 2].len, 4000000, FRAMES, 16, 16);
            beside_kind = i / 2;
        }
        make_undated(at(path, "dated.avi"), i % 2, 1, beside);
        at(out, kinds[i / 2].out);
        for (int k = 0; k < 6; k++) {
            const int from = cuts[k][0], to = cuts[k][1], first = from / 12 * 12;
            int64_t actual = 0;
            if (!takes(PLAIN, i * 6 + k, 5)) {
                continue;
            }
            EQ(copy(path, out, dated_us(from), dated_us(to), &actual), 0);
            EQ(actual, dated_us(first));
            avi_is_copied(path, out, first, to - first, dated_us(first), 1000);
            EQ(tc_one(path, (int)(dated_us(from) / 1000), (int)(dated_us(to) / 1000), (tc_out_t){.path = out, .video = "copy", .audio = "copy"}), 0);
            avi_is_copied(path, out, first, to - first, dated_us(first), 1000 + kinds[i / 2].tick_us / 2);
            CHECK(unlink(out) == 0);
        }
        CHECK(unlink(path) == 0);
    }
    if (beside_kind >= 0) {
        CHECK(unlink(beside) == 0);
    }
    // Where no sound goes on longer, the last pictures are shown behind the end of what the AVI counts, but not behind that of the film.
    for (int hevc = 0; hevc < 2; hevc++) {
        const int count = hevc ? UNDATED_HEVCS : UNDATED;
        int64_t actual = 0;
        make_undated(at(path, "dated.avi"), hevc, 1, NULL);
        EQ(copy(path, at(out, "copied.mkv"), dated_us(count - 1), PION_FFMPEG_UNKNOWN, &actual), 0);
        EQ(actual, dated_us(count - 12));
        avi_is_copied(path, out, count - 12, 12, dated_us(count - 12), 1000);
        CHECK(unlink(path) == 0 && unlink(out) == 0);
    }
}

// H.264 whose pictures are two fields each, with a chunk for each field, 20 ms from one to the next. FFmpeg's decoder gives a picture
// once its second field has come. The two come as one packet, and so whoever reads, seeks or copies finds a film like any other. Others
// have both fields in one chunk.
static void test_avi_dated_fields(void) {
    enum { NONE, MP2, PCM }; // the sound beside them
    static const int kinds[][3] = {{IN_FIELDS, 2, MP2}, {IN_FIELDS, 2, PCM}, {IN_FIELDS, 24, NONE}, {IN_PAIRS, 1, MP2}, {IN_PAIRS, 2, NONE}};
    static const int cuts[][2] = {{0, 17}, {0, 5}, {3, 11}, {7, 16}, {12, 17}, {14, 15}};
    static read_on_t packets[READ_ON];
    char path[512], out[512], mp2[512], pcm[512];
    make_frames_wh(at(mp2, "mp2.avi"), NAMES("avi\0\0mpeg4\0\0g=1\0mp2\0"), 4000000, FRAMES, 16, 16);
    make_frames_wh(at(pcm, "pcm.avi"), NAMES("avi\0\0mpeg4\0\0g=1\0pcm_s16le\0"), 4000000, FRAMES, 16, 16);
    for (int i = 0; i < 5; i++) {
        if (!takes(PLAIN, i, 3)) { // PLAIN covers all five; ASan takes one IN_FIELDS and one IN_PAIRS
            continue;
        }
        const int sound = kinds[i][2];
        const int64_t first_us = dated_us(0) + (kinds[i][0] == IN_FIELDS ? 20000 : 0);
        join_undated(at(path, "fields.avi"), kinds[i][0], kinds[i][1], sound == MP2 ? mp2 : sound == PCM ? pcm : NULL,
                     (int[]){0, kinds[i][0] == IN_FIELDS ? 2 * UNDATED_FIELDED : UNDATED_FIELDED, 0, 0});
        avi_is_dated(path, UNDATED_FIELDED);
        for (int k = read_on_all(path, 0, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, packets); kinds[i][1] == 2 && kinds[i][0] == IN_FIELDS && k-- > 0;) {
            CHECK(packets[k].info[1] != PION_FFMPEG_KIND_VIDEO || packets[k].info[4] == 40000); // as long as both of its fields
        }
        if (takes(PLAIN, i, 3)) { // with ASan one that has a chunk for each field, and one that has both in one
            avi_read_on(path);
        }
        avi_is_sought(path, UNDATED_FIELDED, first_us);
        for (int k = 0; k < 12; k++) {
            const int from = cuts[k / 2][0], to = cuts[k / 2][1], first = from / 6 * 6; // each sixth is a keyframe
            int64_t actual = 0;
            if (sound == NONE || (sound == PCM && k % 2) || !takes(PLAIN, i * 12 + k, 5)) { // an older FFmpeg puts no PCM into MP4
                continue;
            }
            at(out, k % 2 ? "copied.mp4" : "copied.mkv");
            EQ(copy(path, out, first_us + from * 40000, first_us + to * 40000, &actual), 0);
            EQ(actual, first_us + first * 40000);
            avi_is_copied(path, out, first, to - first, first_us + first * 40000, 1000);
            EQ(tc_one(path, (int)(first_us / 1000) + from * 40, (int)(first_us / 1000) + to * 40, (tc_out_t){.path = out, .video = "copy", .audio = "copy"}), 0);
            avi_is_copied(path, out, first, to - first, first_us + first * 40000, sound == MP2 ? 13000 : 1000); // a tick of MP2 is 24 ms
            CHECK(unlink(out) == 0);
        }
        CHECK(unlink(path) == 0);
    }
    CHECK(unlink(mp2) == 0 && unlink(pcm) == 0);
}

// A copy of the sound alone has nothing wait for the pictures: it reads one packet for each that it looks at, and has all of the sound.
static void test_avi_dated_sound(void) {
    static const int64_t only[] = {1};
    static read_on_t all[READ_ON], some[READ_ON];
    char path[512], beside[512], out[512];
    int64_t info[3], actual = 0;
    make(at(beside, "beside.avi"), NAMES("avi\0\0mpeg4\0\0g=1\0pcm_s16le\0"), 4000000);
    make_undated(at(path, "dated.avi"), 0, 1, beside);
    at(out, "sound.mkv");
    int64_t h = pion_ffmpeg_remux_open(out, (int64_t)strlen(out), "", 0, PION_FFMPEG_COPY_ONLY, only, 1, 0);
    CHECK(h > 0);
    EQ(add(h, path, 0, PION_FFMPEG_UNKNOWN, &actual), 0);
    EQ(pion_ffmpeg_remux_start(h), 0);
    for (int32_t rc = 1; rc != 0;) {
        const int before = READ();
        rc = pion_ffmpeg_remux_step(h, 0, info);
        CHECK((rc == 0 || rc == 1) && READ() - before <= 1);
    }
    EQ(pion_ffmpeg_remux_close(h), 0);
    const int n = read_on_all(path, 0, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, all), m = read_on_all(out, 0, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, some);
    int heard = 0;
    for (int k = 0; k < n; k++) {
        if (all[k].info[1] == PION_FFMPEG_KIND_AUDIO) {
            CHECK(heard < m && some[heard].crc == all[k].crc && llabs(some[heard].info[2] - all[k].info[2]) <= 1000);
            heard++;
        }
    }
    CHECK(heard == m && heard > 0);
    CHECK(unlink(path) == 0 && unlink(beside) == 0 && unlink(out) == 0);
}

// The reader shows `count` pictures, those that FFmpeg's decoder shows (`s`), each at the time that this one gives it. All packets but
// `undated` say when their picture is shown, and no two say the same. Only pictures that lack what they refer to are shown by nobody:
// those before the first one, and `unseen` others.
static void avi_is_as_decoded(const char *film, tc_seen_t *s, int count, int undated, int unseen) {
    static read_on_t packets[READ_ON];
    int64_t info[16], r = reader(film, 1, 0);
    int grey = 0, n = read_on_all(film, 0, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, packets);
    uint8_t red[4];
    tc_see(film, s);
    CHECK(r > 0);
    EQ(s->n, count);
    for (int i = 0; i < count; i++) {
        s->us[i] = s->us[i] >= 0 ? s->us[i] : s->us[i - 1] + 40000; // no packet brings out the last ones
        EQ(picture(r, info, &grey, red), 1);
        EQ(info[1], s->us[i]);
        EQ((grey * 219 / 255 - 2) / 4, s->level[i]);
    }
    EQ(picture(r, info, &grey, red), 0);
    EQ(pion_ffmpeg_reader_close(r), 0);
    for (int k = 0; k < n; k++) {
        const int64_t us = packets[k].info[2];
        int found = us == PION_FFMPEG_UNKNOWN || us < s->us[0];
        CHECK(k == 0 || packets[k].info[3] > packets[k - 1].info[3]);
        CHECK(us == PION_FFMPEG_UNKNOWN || us >= packets[k].info[3]);
        for (int i = 0; i < count; i++) {
            found |= us == s->us[i];
        }
        for (int i = 0; i < k; i++) {
            CHECK(us == PION_FFMPEG_UNKNOWN || us != packets[i].info[2]);
        }
        undated -= us == PION_FFMPEG_UNKNOWN;
        unseen -= !found;
    }
    EQ(undated, 0);
    EQ(unseen, 0);
}

// HEVC whose B pictures refer to earlier ones alone, as encoders for calls, in cameras and in graphics chips make them: each is shown when
// its own packet comes. FFmpeg's demuxer has one wait in every film with B pictures, and only the header of the film says that none does.
static void test_avi_dated_in_order(void) {
    static const int cuts[][2] = {{0, 17}, {0, 4}, {3, 11}, {7, 16}, {12, 17}, {14, 15}};
    static tc_seen_t s;
    char path[512], beside[512], out[512];
    for (int i = 0; i < 3; i++) {
        int64_t info[16];
        char format[PION_FFMPEG_NAME_CAP];
        join_undated(at(path, "order.avi"), IN_CODED_ORDER, UNDATED_APART[i], NULL, (int[]){0, UNDATED_KEPT, 0, 0});
        avi_is_as_decoded(path, &s, UNDATED_KEPT, 0, 0);
        EQ(s.us[0], 0);
        avi_is_sought(path, UNDATED_KEPT, 0);
        const int64_t r = reader(path, 1, 0);
        EQ(pion_ffmpeg_reader_info(r, info, format), 1);
        EQ(info[0], UNDATED_KEPT * 40000);
        EQ(pion_ffmpeg_reader_close(r), 0);
        CHECK(unlink(path) == 0);
    }
    make(at(beside, "beside.avi"), NAMES("avi\0\0mpeg4\0\0g=1\0mp2\0"), 4000000);
    join_undated(path, IN_CODED_ORDER, 1, beside, (int[]){0, UNDATED_KEPT, 0, 0});
    avi_is_dated(path, UNDATED_KEPT);
    for (int k = 0; k < 12; k++) {
        const int from = cuts[k / 2][0], to = cuts[k / 2][1], first = from / 6 * 6; // each sixth is a keyframe
        int64_t actual = 0;
        if (!takes(PLAIN, k, 5)) {
            continue;
        }
        at(out, k % 2 ? "copied.mp4" : "copied.mkv");
        EQ(copy(path, out, from * 40000, to * 40000, &actual), 0);
        EQ(actual, first * 40000);
        avi_is_copied(path, out, first, to - first, first * 40000, 1000);
        EQ(tc_one(path, from * 40, to * 40, (tc_out_t){.path = out, .video = "copy", .audio = "copy"}), 0);
        avi_is_copied(path, out, first, to - first, first * 40000, 13000); // a tick of MP2 is 24 ms
        CHECK(unlink(out) == 0);
    }
    CHECK(unlink(path) == 0 && unlink(beside) == 0);
}

// Where it cannot be told when a picture is shown, nothing is said up to the next keyframe. FFmpeg's decoder then goes by the packet
// that brings the picture out, as ever, and a copy that would have to say it is refused.
static void test_avi_dated_not(void) {
    static const struct {
        int which, parts[4], count, undated;
        int64_t from_us; // from when on it can be copied
    } films[] = {
        {IN_FIELDS_ANEW, {0, 32, 0, 0}, 16, 12, 540000}, // a new count begins without a keyframe
        {IN_FRAMES_ANEW, {0, 26, 0, 0}, 26, 12, 960000},
        {IN_FIELDS, {3, 34, 0, 0}, 11, 5, 0},            // no keyframe at first, and of the first picture the second field alone
        {0, {5, 48, 0, 0}, 36, 4, 0},
        {IN_FIELDS, {0, 5, 6, 34}, 16, 1, 0},        // the second field is missing of a picture: of one that others refer to,
        {IN_FIELDS, {0, 7, 8, 34}, 16, 1, 320000},   // of one that no other refers to,
        {IN_FIELDS, {0, 9, 10, 34}, 16, 17, 560000}, // of a keyframe,
        {IN_FIELDS, {0, 1, 2, 34}, 16, 7, 320000},   // of the first one,
        {IN_FIELDS, {0, 33, 0, 0}, 16, 1, -1},       // and of the last
        {IN_FIELDS, {0, 4, 5, 34}, 16, 1, 0},        // here the first field is
    };
    static tc_seen_t film, copied;
    char path[512], out[512];
    at(out, "copied.mkv");
    for (int i = 0; i < (int)(sizeof(films) / sizeof(films[0])); i++) {
        const int64_t from_us = films[i].from_us;
        int64_t actual = 0;
        join_undated(at(path, "not.avi"), films[i].which, films[i].which == 0 ? 1 : 2, NULL, films[i].parts);
        avi_is_as_decoded(path, &film, films[i].count, films[i].undated, 0);
        if (from_us != 0) {
            EQ(copy(path, out, from_us > 0 ? from_us - 20000 : 0, PION_FFMPEG_UNKNOWN, &actual), PION_FFMPEG_E_NO_TIMES);
        }
        if (from_us >= 0) {
            EQ(copy(path, out, from_us, PION_FFMPEG_UNKNOWN, &actual), 0);
            EQ(actual, from_us);
            tc_see(out, &copied);
            const int left = film.n - copied.n;
            CHECK(from_us == 0 ? left == 0 : left >= 0 && film.us[left] == from_us);
            for (int k = 0; k < copied.n; k++) {
                EQ(copied.level[k], film.level[left + k]);
                CHECK(llabs(copied.us[k] - copied.us[0] - film.us[left + k] + film.us[left]) <= 1000);
            }
            CHECK(unlink(out) == 0);
        }
        CHECK(unlink(path) == 0);
    }
    // Without the first field of a picture one packet has its second field and the first one of the next picture. The decoder shows neither
    // of the two, and gives that packet the place of the field that is shown sooner. By that of the other one four pictures came too early.
    join_undated(path, IN_FIELDS, 2, NULL, (int[]){0, 12, 13, 34});
    avi_is_as_decoded(path, &film, 15, 1, 1);
    CHECK(unlink(path) == 0);
}

// Of two streams of pictures in one film each is dated as it is alone, the last ones of the one that ends first too. In the last film more
// lies behind those than is ever kept waiting, 30 packets of the other stream. They are dated then, and that one, of which a later picture
// has come already but not the next one, goes on waiting.
static void test_avi_dated_beside(void) {
    static read_on_t alone[2][READ_ON], both[READ_ON];
    char first[512], second[512], pair[512];
    for (int i = 0; i < 7; i++) {
        const int many = i / 2 % 3 * 5 + 4, is_long = i == 6;
        join_undated(at(first, "first.avi"), 0, 1, NULL, (int[]){0, i % 2 ? UNDATED : many, 0, 0});
        join_undated(at(second, "second.avi"), 0, 1, NULL, (int[]){0, i % 2 ? many : UNDATED, 0, 0});
        make_pair(at(pair, "pair.avi"), first, second, is_long ? (32 << 20) / 30 : 0);
        int counts[2] = {read_on_all(first, 0, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, alone[0]),
                         read_on_all(second, 0, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, alone[1])}, seen[2] = {0, 0};
        const int n = read_on_all(pair, 0, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, both);
        EQ(n, counts[0] + counts[1]);
        for (int k = 0; k < n; k++) {
            const int of = (int)both[k].info[0];
            const read_on_t *a = &alone[of][seen[of]++];
            CHECK(both[k].info[2] == a->info[2] && both[k].info[3] == a->info[3] && (is_long || both[k].crc == a->crc));
        }
        CHECK(unlink(first) == 0 && unlink(second) == 0 && unlink(pair) == 0);
    }
}

#if defined(PION_FFMPEG_TESTING) // whose listener it takes (`pion_ffmpeg_sound_test.h`)
// A film with so much sound that far more of it lies between two pictures than a reader finds enough to go on.
static void make_loud(const char *path, int frames) {
    enum { LOUD = 192000, EARS = 7 };
    static uint8_t rgba[W * H * 4];
    static int16_t pcm[LOUD / FPS * EARS];
    int64_t cfg[PION_FFMPEG_WCFG_CELLS + PION_FFMPEG_ACFG_CELLS] = {1, W, H, FPS, 1, 4000000, 1, 0, 0, 1, 0, 0, 0, 0, [PION_FFMPEG_WCFG_CELLS] = LOUD, EARS, 0};
    int64_t w = writer(path, NAMES("avi\0\0mpeg4\0\0g=1\0pcm_s32le\0"), cfg);
    CHECK(w > 0);
    for (int i = 0; i < frames; i++) {
        for (int k = 0; k < LOUD / FPS * EARS; k++) {
            pcm[k] = (int16_t)(i * 1000 + k % 999);
        }
        EQ(pion_ffmpeg_writer_video(w, rgba, sizeof(rgba), -1), 1);
        EQ(pion_ffmpeg_writer_audio(w, 0, (uint8_t *)pcm, sizeof(pcm)), 0);
    }
    EQ(pion_ffmpeg_writer_finish(w), 0);
    EQ(pion_ffmpeg_writer_close(w), 0);
}

// While pictures wait for the one that dates them, nobody waits who did not ask for that, and both come as they do from the file. When a
// feed fails or falls silent, whatever came whole is given first, all but the two pictures that the decoder keeps.
static void test_avi_dated_feed(void) {
    static given_t film, part;
    static read_on_t packets[READ_ON];
    char path[512], beside[512];
    int64_t cfg[PION_FFMPEG_RCFG_CELLS] = {1, 1, [PION_FFMPEG_RCFG_THREADS] = 1};
    make_frames_wh(at(beside, "beside.avi"), NAMES("avi\0\0mpeg4\0\0g=1\0pcm_s16le\0"), 4000000, 4 * FPS, 16, 16);
    for (int hevc = 0; hevc < 2; hevc++) {
        const int count = hevc ? UNDATED_HEVCS : UNDATED;
        server_t v;
        pthread_t t;
        int64_t len = 0;
        join_undated(at(path, "feed.avi"), hevc, 1, beside, (int[]){0, count, 0, count});
        uint8_t *data = slurp(path, &len);
        learn_film(pion_ffmpeg_reader_open_bytes(data, len, cfg), &film);
        EQ(film.n[0], 2 * count);
        const int n = read_on_all(path, 0, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, packets);
        for (int i = 0; i < 4; i++) {
            int later = 0;
            server(data, len, i % 2 == 0 ? 977 : 65536, 60000, &t, &v);
            listener_t l = listener(pion_ffmpeg_reader_open_feed(v.feed, cfg), &film);
            if (i < 2) {
                EQ(hear_all(&l, &later), 0);
                EQ(l.x.at[1], film.n[1]);
            }
            by_turns(&l, (uint32_t)i, -1);
            is_all(&l);
            EQ(pion_ffmpeg_reader_close(l.x.h), 0);
            pthread_join(t, NULL);
            EQ(pion_ffmpeg_feed_close(v.feed), 0);
        }
        const int64_t end = hevc ? PION_FFMPEG_E_FEED_TIMEOUT : PION_FFMPEG_E_FEED_FAILED;
        for (int alone = 0; alone < 2; alone++) {
            server(data, len, 977, 300, NULL, &v);
            v.stop = len * 2 / 3;
            v.then = 1 + hevc;
            CHECK(pthread_create(&t, NULL, serve, &v) == 0);
            int64_t h = pion_ffmpeg_reader_open_feed(v.feed, cfg), rc;
            CHECK(h > 0);
            listener_t l = listener(h, &part);
            if (!alone) {
                EQ(learn_rest(h, &part), end);
            } else {
                rc = hear_there(&l);
                CHECK(rc == (hevc ? LATER : end));
                while ((rc = hear(&l, PLENTY, 1)) == 1) {
                }
                EQ(rc, end);
                while ((rc = next_picture(&l.x, 0)) > 0) {
                }
                EQ(rc, end);
                EQ(l.x.at[0], part.n[0]);
                EQ(l.x.at[1], part.n[1]);
            }
            EQ(pion_ffmpeg_reader_close(h), 0);
            pthread_join(t, NULL);
            EQ(pion_ffmpeg_feed_close(v.feed), 0);
            int whole[2] = {0, 0};
            for (int k = 0; k < n; k++) { // a chunk has 8 bytes in front
                whole[packets[k].info[1] == PION_FFMPEG_KIND_AUDIO] += packets[k].info[6] + 8 + packets[k].info[5] <= v.until;
            }
            CHECK(whole[0] > 20 && whole[0] < film.n[0]);
            EQ(part.n[0], whole[0] - 2);
            EQ(part.n[1], whole[1]);
        }
        free(data);
        CHECK(unlink(path) == 0);
    }
    // What a picture waits for may not be there yet, though all was there that the reader wants before it goes on. To open such a film
    // FFmpeg reads the 5 MB that it probes at most.
    int64_t len = 0;
    make_loud(beside, 36);
    join_undated(at(path, "feed.avi"), 0, 1, beside, (int[]){0, 36, 0, 0});
    uint8_t *data = slurp(path, &len);
    learn_film(pion_ffmpeg_reader_open_bytes(data, len, cfg), &film);
    for (int silent = 0; silent < 2; silent++) {
        server_t v;
        pthread_t t;
        int later = 0;
        server(data, len, 977, silent ? 300 : 60000, NULL, &v);
        v.stop = silent ? len * 7 / 8 : -1;
        v.then = 2;
        CHECK(pthread_create(&t, NULL, serve, &v) == 0);
        listener_t l = listener(pion_ffmpeg_reader_open_feed(v.feed, cfg), &film);
        if (silent) {
            EQ(hear_there(&l), LATER);
        } else {
            EQ(hear_all(&l, &later), 0);
            by_turns(&l, 1, -1);
            is_all(&l);
        }
        EQ(pion_ffmpeg_reader_close(l.x.h), 0);
        pthread_join(t, NULL);
        EQ(pion_ffmpeg_feed_close(v.feed), 0);
    }
    free(data);
    CHECK(unlink(path) == 0 && unlink(beside) == 0);
}
#endif

// Drops Annex B parameter sets (SPS/PPS for H.264; VPS/SPS/PPS for HEVC) in place so later keyframes in a joined part rely on the
// decoder keeping the parameter sets learned from the start of that part.
static int strip_annexb_param_sets(AVPacket *pkt, int hevc) {
    uint8_t *d = pkt->data;
    int len = pkt->size, out = 0, dropped = 0, pos = 0;
    while (pos < len) {
        int sc = 0;
        while (pos + 3 <= len) {
            if (d[pos] == 0 && d[pos + 1] == 0 && d[pos + 2] == 1) {
                sc = 3;
                break;
            }
            if (pos + 4 <= len && d[pos] == 0 && d[pos + 1] == 0 && d[pos + 2] == 0 && d[pos + 3] == 1) {
                sc = 4;
                break;
            }
            pos++;
        }
        if (sc == 0) {
            break;
        }
        int start = pos;
        int nalu = pos + sc;
        pos = nalu;
        while (pos + 3 <= len) {
            if (d[pos] == 0 && d[pos + 1] == 0 && (d[pos + 2] == 1 || (pos + 4 <= len && d[pos + 2] == 0 && d[pos + 3] == 1))) {
                break;
            }
            pos++;
        }
        if (pos + 3 > len) {
            pos = len;
        }
        int nt = nalu < pos ? (hevc ? ((d[nalu] >> 1) & 0x3f) : (d[nalu] & 0x1f)) : -1;
        int is_ps = hevc ? (nt == 32 || nt == 33 || nt == 34) : (nt == 7 || nt == 8);
        if (is_ps) {
            dropped++;
        } else {
            memmove(d + out, d + start, (size_t)(pos - start));
            out += pos - start;
        }
    }
    pkt->size = out;
    return dropped;
}

// Joins two embedded Annex B streams into one AVI where the second part's parameter sets appear only on its first picture.
static void join_two_undated_once_ps(const char *path, const char *first_b64, int first_n, const char *second_b64, int second_n, int hevc) {
    char raw[2][512];
    const char *b64[2] = {first_b64, second_b64};
    int want[2] = {first_n, second_n};
    AVFormatContext *in[2] = {NULL, NULL}, *out = NULL;
    AVPacket *pkt = av_packet_alloc();
    CHECK(pkt != NULL && avformat_alloc_output_context2(&out, NULL, "avi", path) >= 0);
    for (int k = 0; k < 2; k++) {
        uint8_t bytes[1024];
        int size = av_base64_decode(bytes, b64[k], sizeof(bytes));
        CHECK(size > 0);
        rewrite(at(raw[k], k == 0 ? (hevc ? "once0.hevc" : "once0.h264") : (hevc ? "once1.hevc" : "once1.h264")), bytes, (size_t)size);
        CHECK(avformat_open_input(&in[k], raw[k], NULL, NULL) >= 0 && avformat_find_stream_info(in[k], NULL) >= 0);
    }
    AVStream *st = avformat_new_stream(out, NULL);
    CHECK(st != NULL && avcodec_parameters_copy(st->codecpar, in[0]->streams[0]->codecpar) >= 0);
    st->codecpar->codec_tag = hevc ? MKTAG('H', 'E', 'V', 'C') : MKTAG('H', '2', '6', '4');
    st->time_base = (AVRational){1, FPS};
    CHECK(avio_open(&out->pb, path, AVIO_FLAG_WRITE) >= 0 && avformat_write_header(out, NULL) >= 0);
    int n = 0, stripped = 0;
    for (int k = 0; k < 2; k++) {
        for (int i = 0; i < want[k]; i++) {
            CHECK(av_read_frame(in[k], pkt) >= 0);
            if (k == 1 && i > 0) {
                stripped += strip_annexb_param_sets(pkt, hevc);
            }
            pkt->pts = pkt->dts = n++;
            pkt->duration = 1;
            pkt->stream_index = 0;
            CHECK(av_interleaved_write_frame(out, pkt) >= 0);
        }
    }
    CHECK(stripped > 0);
    CHECK(av_write_trailer(out) >= 0);
    avio_closep(&out->pb);
    avformat_free_context(out);
    avformat_close_input(&in[0]);
    avformat_close_input(&in[1]);
    av_packet_free(&pkt);
    CHECK(unlink(raw[0]) == 0 && unlink(raw[1]) == 0);
}

// A film that is over before the decoder gave anything, and films of two parts.
static void test_avi_dated_parts(void) {
    static read_on_t all[READ_ON], joined[READ_ON];
    char path[512];
    at(path, "parts.avi");
    for (int i = 0; i < 16; i++) {
        if (!takes(PLAIN, i, 5)) {
            continue;
        }
        join_undated(path, i % 2, 1, NULL, (int[]){0, i / 2 + 1, 0, 0});
        avi_is_dated(path, i / 2 + 1);
    }
    join_undated(path, 0, 1, NULL, (int[]){0, 14, 0, 30});
    avi_is_dated(path, 44);
    join_undated(path, 1, 1, NULL, (int[]){0, 12, 12, 36});
    avi_is_dated(path, 36);

    // Some pictures of the second part lack what lies in front of it. They cannot be decoded, but have their places: behind all of the
    // first part. It begins with a keyframe that is shown behind the next three, or with no keyframe, and then its count is far behind.
    static const int JOINED[][5] = {{0, 0, 14, 9, UNDATED}, {3, 0, UNDATED_COUNTED, 3, UNDATED_COUNTED}};
    for (int i = 0; i < 2; i++) {
        const int *parts = JOINED[i] + 1;
        join_undated(path, JOINED[i][0], 1, NULL, (int[]){0, parts[3], 0, 0});
        EQ(read_on_all(path, 0, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, all), parts[3]);
        join_undated(path, JOINED[i][0], 1, NULL, parts);
        const int n = read_on_all(path, 0, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, joined);
        EQ(n, parts[1] + parts[3] - parts[2]);
        for (int k = 0; k < n; k++) {
            const int second = k >= parts[1];
            int place = second ? parts[1] : 0;
            for (int j = second ? parts[2] : 0; j < parts[second ? 3 : 1]; j++) {
                place += all[j].info[2] < all[second ? k - parts[1] + parts[2] : k].info[2];
            }
            EQ(joined[k].info[2], dated_us(place));
        }
    }

    // From the fifth picture on the decoder has one more wait, which nobody knows before one comes that is late. That one is shown at
    // once. Only the one in front of it, which is gone by then, has a time that is too early. Jumping back before that point returns to
    // the earlier delay, while jumping behind it keeps the higher one.
    int64_t info[16], us = 0;
    int grey[2] = {-1, -1}, greys[UNDATED_GROWN + UNDATED_GROWN - 4];
    uint8_t red[4];
    const int grown2 = UNDATED_GROWN + UNDATED_GROWN - 4;
    join_undated(path, 2, 1, NULL, (int[]){0, UNDATED_GROWN, 4, UNDATED_GROWN});
    EQ(read_on_all(path, 0, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, all), grown2);
    for (int k = 0; k < grown2; k++) {
        CHECK(all[k].info[2] >= all[k].info[3]);
        for (int i = 0; i < k; i++) {
            CHECK(all[i].info[2] != all[k].info[2]);
        }
    }
    int64_t r = reader(path, 1, 0);
    CHECK(r > 0);
    for (int pass = 0; pass < 2; pass++) {
        if (pass == 1) {
            EQ(pion_ffmpeg_reader_seek(r, 0), 0);
        }
        us = 0;
        grey[0] = -1;
        for (int i = 0; i < grown2; i++) {
            EQ(picture(r, info, &grey[1], red), 1);
            CHECK(i == UNDATED_GROWN || grey[1] > grey[0]);
            CHECK(info[1] > us);
            EQ(info[1], (i + (i < 5 ? 1 : 2)) * 40000);
            if (pass == 0) {
                greys[i] = grey[1];
            } else {
                EQ(grey[1], greys[i]);
            }
            grey[0] = grey[1];
            us = info[1];
        }
        EQ(picture(r, info, &grey[1], red), 0);
    }
    // Seeking to individual pictures in the first part (before delay rose) returns the exact picture and time.
    for (int i = 0; i < 4; i++) {
        EQ(pion_ffmpeg_reader_seek(r, (i + 1) * 40000), 0);
        EQ(picture(r, info, &grey[1], red), 1);
        EQ(info[1], (i + 1) * 40000);
        EQ(grey[1], greys[i]);
    }
    // Seeking directly to the later keyframe (after delay rose) keeps the raised delay from its first picture on.
    EQ(pion_ffmpeg_reader_seek(r, (UNDATED_GROWN + 2) * 40000), 0);
    for (int i = UNDATED_GROWN; i < grown2; i++) {
        EQ(picture(r, info, &grey[1], red), 1);
        EQ(info[1], (i + 2) * 40000);
        EQ(grey[1], greys[i]);
    }
    EQ(picture(r, info, &grey[1], red), 0);
    EQ(pion_ffmpeg_reader_close(r), 0);
    // Visiting the later part first records its later raise; rewinding still uses the base delay for the first part and tightens the
    // remembered DTS when reading through the middle part, so jumping back to the later part then keeps the raised delay from its start.
    r = reader(path, 1, 0);
    CHECK(r > 0);
    EQ(pion_ffmpeg_reader_seek(r, (UNDATED_GROWN + 2) * 40000), 0);
    while (picture(r, info, &grey[1], red) == 1) {
    }
    EQ(pion_ffmpeg_reader_seek(r, 0), 0);
    for (int i = 0; i < grown2; i++) {
        EQ(picture(r, info, &grey[1], red), 1);
        EQ(info[1], (i + (i < 5 ? 1 : 2)) * 40000);
        EQ(grey[1], greys[i]);
    }
    EQ(picture(r, info, &grey[1], red), 0);
    EQ(pion_ffmpeg_reader_seek(r, (UNDATED_GROWN + 2) * 40000), 0);
    for (int i = UNDATED_GROWN; i < grown2; i++) {
        EQ(picture(r, info, &grey[1], red), 1);
        EQ(info[1], (i + 2) * 40000);
        EQ(grey[1], greys[i]);
    }
    EQ(picture(r, info, &grey[1], red), 0);
    EQ(pion_ffmpeg_reader_close(r), 0);
    // Stream-copying out of the deeper-delay part with Transcoder must keep even 40 ms picture intervals from its leading keyframe on.
    char copied[512];
    at(copied, "parts_copy.mkv");
    EQ(tc_one(path, (UNDATED_GROWN + 6) * 40, 0, (tc_out_t){.path = copied, .video = "copy"}), 0);
    r = reader(copied, 1, 0);
    CHECK(r > 0);
    for (int i = UNDATED_GROWN; i < grown2; i++) {
        EQ(picture(r, info, &grey[1], red), 1);
        EQ(info[1], (i - UNDATED_GROWN) * 40000);
        EQ(grey[1], greys[i]);
    }
    EQ(picture(r, info, &grey[1], red), 0);
    EQ(pion_ffmpeg_reader_close(r), 0);
    CHECK(unlink(copied) == 0);
    CHECK(unlink(path) == 0);

    // A second part whose parameter sets appear only on its first picture (no repeat-headers): after reading straight through raises
    // the reorder delay (from 1 to 2 for H.264, and by two from 0 to 2 for HEVC with a 1-picture final keyframe group), seeking inside
    // the second part's later GOPs must restore the full delay at once, keep the decoder's learned parameter sets, and land on the
    // exact picture and time, for both H.264 and HEVC.
    for (int hevc = 0; hevc < 2; hevc++) {
        const int first_n = hevc ? 12 : 4, second_n = hevc ? 22 : 24, total = first_n + second_n;
        int64_t times[48];
        int pgreys[48];
        join_two_undated_once_ps(path, hevc ? UNDATED_KEEPS : UNDATED_GROWS, first_n, hevc ? UNDATED_HEVC : UNDATED_H264, second_n, hevc);
        r = reader(path, 1, 0);
        CHECK(r > 0);
        for (int i = 0; i < total; i++) {
            EQ(picture(r, info, &pgreys[i], red), 1);
            times[i] = info[1];
            CHECK(i == 0 || times[i] > times[i - 1]);
        }
        EQ(picture(r, info, &grey[1], red), 0);
        // Seek inside the second part's later GOPs (no inline parameter sets) while the decoder holds part 2's parameter sets.
        // For HEVC, k = total - 1 is a lone final keyframe where delay must rise by two (0 -> 2) on that single packet.
        for (int k = first_n + 12; k < total; k++) {
            EQ(pion_ffmpeg_reader_seek(r, times[k]), 0);
            EQ(picture(r, info, &grey[1], red), 1);
            EQ(info[1], times[k]);
            EQ(grey[1], pgreys[k]);
        }
        EQ(pion_ffmpeg_reader_seek(r, times[first_n + 12]), 0);
        for (int k = first_n + 12; k < total; k++) {
            EQ(picture(r, info, &grey[1], red), 1);
            EQ(info[1], times[k]);
            EQ(grey[1], pgreys[k]);
        }
        EQ(picture(r, info, &grey[1], red), 0);
        // Seek back into the first part (base delay), then back to part 2's start (which carries part 2's parameter sets).
        for (int k = 0; k < 4; k++) {
            EQ(pion_ffmpeg_reader_seek(r, times[k]), 0);
            EQ(picture(r, info, &grey[1], red), 1);
            EQ(info[1], times[k]);
            EQ(grey[1], pgreys[k]);
        }
        EQ(pion_ffmpeg_reader_seek(r, times[first_n]), 0);
        for (int k = first_n; k < total; k++) {
            EQ(picture(r, info, &grey[1], red), 1);
            EQ(info[1], times[k]);
            EQ(grey[1], pgreys[k]);
        }
        EQ(picture(r, info, &grey[1], red), 0);
        EQ(pion_ffmpeg_reader_close(r), 0);
        // Stream-copying out of part 2's first GOP with Transcoder must also keep even 40 ms intervals from its leading keyframe on.
        EQ(tc_one(path, (int)(times[first_n + 6] / 1000), 0, (tc_out_t){.path = copied, .video = "copy"}), 0);
        r = reader(copied, 1, 0);
        CHECK(r > 0);
        for (int k = 0; k < second_n; k++) {
            EQ(picture(r, info, &grey[1], red), 1);
            EQ(info[1], k * 40000);
            EQ(grey[1], pgreys[first_n + k]);
        }
        EQ(picture(r, info, &grey[1], red), 0);
        EQ(pion_ffmpeg_reader_close(r), 0);
        CHECK(unlink(copied) == 0);
        CHECK(unlink(path) == 0);
    }
}

// Behind the last pictures nothing comes that would date them, but 36 MiB of sound. They do not wait for all of that.
static void test_avi_dated_long(void) {
    char path[512], beside[512];
    make_frames_wh(at(beside, "beside.avi"), NAMES("avi\0\0mpeg4\0\0g=1\0pcm_s16le\0"), 4000000, FRAMES, 16, 16);
    make_undated(at(path, "long.avi"), 0, 1, beside);
    const uint32_t mib = 1 << 20, many = 36, list = 4 + many * (8 + mib), riff = 4 + 8 + list;
    uint8_t *sound = calloc(1, mib), head[24], chunk[8] = "01wb";
    memcpy(head, "RIFF....AVIXLIST....movi", sizeof(head));
    FILE *f = fopen(path, "ab");
    CHECK(sound != NULL && f != NULL);
    AV_WL32(head + 4, riff);
    AV_WL32(head + 16, list);
    AV_WL32(chunk + 4, mib);
    CHECK(fwrite(head, 1, sizeof(head), f) == sizeof(head));
    for (uint32_t i = 0; i < many; i++) {
        CHECK(fwrite(chunk, 1, sizeof(chunk), f) == sizeof(chunk) && fwrite(sound, 1, mib, f) == mib);
    }
    CHECK(fclose(f) == 0);
    free(sound);
    int64_t h = pion_ffmpeg_inspect_open(path, (int64_t)strlen(path), NULL, 0, 0, -1, PION_FFMPEG_UNKNOWN, PION_FFMPEG_UNKNOWN, 1);
    CHECK(h > 0);
    int64_t sum = 0, bytes = 0;
    int pictures = 0, before = READ(), read = 0;
    for (int32_t rc = 1; rc != 0;) {
        int64_t info[16];
        uint8_t *data = NULL;
        rc = pion_ffmpeg_inspect_next_packet_data(h, info, &data, NULL, NULL);
        CHECK(rc == 0 || rc == 1);
        pion_ffmpeg_free(data);
        if (rc == 1 && info[1] == PION_FFMPEG_KIND_VIDEO) {
            CHECK(info[2] >= info[3] && info[2] < dated_us(UNDATED));
            sum += info[2] - dated_us(pictures++);
            read = READ() - before;
        } else if (rc == 1) {
            bytes += info[5];
        }
    }
    EQ(pictures, UNDATED);
    EQ(sum, 0);
    CHECK(bytes > (int64_t)many * mib);
    CHECK(READ() == 0 || (read > 1000 && read < (READ() - before) * 9 / 10)); // which only the build for tests counts
    EQ(pion_ffmpeg_inspect_close(h), 0);
    CHECK(unlink(path) == 0 && unlink(beside) == 0);
}

// The subtitles of an AVI say themselves when they are shown. FFmpeg gives each the number of those before it for a time, and counts on
// behind a jump to a byte. In the first film pictures wait to be dated as the reader leaves, and the last subtitle waits among them. Then
// they have text beside them, with which FFmpeg by itself loses one, and their clock begins at 500. In the last film a picture comes each
// second, so that a jump leads to a keyframe and not always to the beginning.
static void test_avi_subtitles(void) {
    static const cue_t cues[] = {
        {0, 300000, 1, {{4, 2, 30, 6, 0}}, 0},
        {400000, 700000, 1, {{8, 30, 48, 10, 0}}, 0},
        {1200000, 1240000, 1, {{16, 20, 48, 10, 0}}, 0},
        {1280000, 1900000, 1, {{2, 4, 20, 8, 0}}, 0},
    };
    if (avcodec_find_decoder(AV_CODEC_ID_XSUB) == NULL) {
        printf("skipped: subtitles of an AVI, no xsub\n"); // a slim build of FFmpeg
        return;
    }
    static const worded_t ways[] = {{0, 0, {0, 0}, 0, 0}, {1, 0, {0, 0}, 2, 0}, {1, 1, {20, 0}, 2, 0}, {2, 0, {AT_THE_END, AT_THE_END}, 2, 0}};
    char path[512], film[512], worded[512];
    subtitle_t s;
    make_undated(at(film, "undated.avi"), 0, 1, NULL);
    BESIDE = "undated.avi";
    film_t f = {"avi", AV_CODEC_ID_XSUB, W, H, UNDATED, 40000, 0, 1, 0, -1};
    make_film(at(path, "subtitled.avi"), &f, cues, 4);
    BESIDE = "a.mkv";
    for (int n = 0; n < 4; n++) { // left behind so many
        int64_t r = bitmap_reader(path, -1);
        for (int i = 0; i < n; i++) {
            CHECK(next_subtitle(r, &s) > 0);
            check_subtitle(&s, &cues[i], cues[i].end_us, W, H, 1);
            pion_ffmpeg_free(s.data);
        }
        EQ(pion_ffmpeg_reader_seek(r, 0), 0);
        check_reads(r, cues, 4, W, H, 1);
    }
    for (int i = 0; i < 2 * (int)FF_ARRAY_ELEMS(ways); i++) {
        make_edited(at(worded, "worded.avi"), path, ways[i / 2], (edited_t){.from = i % 2 * 500, .unmarked = i % 2});
        check_reads(bitmap_reader(worded, -1), cues, 4, W, H, 1);
    }
    // An AVI without text subtitles still reopens on rewind, so a damaged XSUB index entry does not lose earlier subtitles after seek(0).
    {
        int64_t len = 0;
        uint8_t *bytes = slurp(path, &len);
        uint8_t *e = indexed_first(bytes, len), *first_sb = NULL;
        for (; e + 16 <= bytes + len; e += 16) {
            if (memcmp(e + 2, "sb", 2) == 0) {
                first_sb = e;
                break;
            }
        }
        CHECK(first_sb != NULL);
        // Drop subtitle 0 from idx1 so entry 0 points to subtitle 1; reopening reads movi sequentially and keeps cue 0, whereas index seek skips it.
        first_sb[0] = '9';
        rewrite(at(worded, "damaged_xsub.avi"), bytes, (size_t)len);
        free(bytes);
        int64_t r = bitmap_reader(worded, -1);
        CHECK(next_subtitle(r, &s) > 0);
        check_subtitle(&s, &cues[0], cues[0].end_us, W, H, 1);
        pion_ffmpeg_free(s.data);
        CHECK(next_subtitle(r, &s) > 0);
        check_subtitle(&s, &cues[1], cues[1].end_us, W, H, 1);
        pion_ffmpeg_free(s.data);
        EQ(pion_ffmpeg_reader_seek(r, 0), 0);
        check_reads(r, cues, 4, W, H, 1);
        CHECK(unlink(worded) == 0);
    }
    cue_t far[4];
    for (int i = 0; i < 4; i++) {
        far[i] = cues[i];
        far[i].at_us *= 100;
        far[i].end_us *= 100;
    }
    f.named = 0; // so it is that of the pictures
    f.pictures = 200;
    f.step_us = 1000000;
    make_film(path, &f, far, 4);
    check_reads(bitmap_reader(path, -1), far, 4, W, H, 1);
    make_worded(worded, path, ways[1]);
    check_reads(bitmap_reader(worded, -1), far, 4, W, H, 1);
    CHECK(unlink(path) == 0 && unlink(film) == 0 && unlink(worded) == 0);
}
