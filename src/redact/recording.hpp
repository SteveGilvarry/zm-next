// Reading a recording with FFmpeg, outside the pipeline: what is in it, its
// pictures one by one (to check the copy, and for the preview), and putting the
// masked video into a file that names nothing.

#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace zm::redact {

struct Recording {
    int width = 0, height = 0;
    int64_t frames = 0;        // about how many, 0 when it can't be told
    double fps = 0;
    bool sound = false;
    bool turned = false;       // a player turns or flips the picture before it shows it
};

// Throws std::runtime_error when the file can't be read.
Recording probe(const std::string& file);

// A decoded picture. The planes are only valid during the call.
struct Picture {
    int64_t pts_usec = 0;
    int width = 0, height = 0;
    bool yuv420 = false;       // 8 bits, a full size plane and two of half the size
    const uint8_t* plane[3] = {};
    int stride[3] = {};
    // Tightly packed RGB24, no wider than `max_width`.
    std::function<bool(int max_width, std::vector<uint8_t>& rgb, int& w, int& h)> rgb;
};

// Decode every picture in order. `each` returns false to stop early.
void read_pictures(const std::string& file, const std::function<bool(const Picture&)>& each);

// Copy the video of `masked`, and the sound of `original` when asked, into
// `file`. The copy starts at zero and carries no metadata, only the shape of the
// original's pixels. Returns the ending that suits it, ".mp4" or ".mkv".
std::string write_copy(const std::string& masked, const std::string& original, bool sound, const std::string& file);

// Put the pictures of `video` that can be decoded by themselves into `file`, one
// second apart. Returns the place of each among all pictures, from 0.
std::vector<int> write_sample(const std::string& video, const std::string& file);

}  // namespace zm::redact
