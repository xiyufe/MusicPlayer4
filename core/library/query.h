#pragma once

#include <cstdint>
#include <string>

namespace core::library {

// 专辑列表项 —— listAlbums 返回
struct AlbumListItem {
    int64_t     id = 0;
    std::string title;
    std::string artist_name;   // album artist 的名字（有兜底：未知时是 "未知艺术家"）
    int         year = 0;
    int         track_count = 0;   // 专辑内 tracks 行总数（含 has_local_file = 0）
};

// 艺术家列表项 —— listArtists 返回
struct ArtistListItem {
    int64_t     id = 0;
    std::string name;
    int         track_count = 0;   // // 作为任意角色参与的曲目数（在同一曲目担任不同角色只计一次）
    int         album_count = 0;   // 作为 album_artist 的专辑数
};

// 曲目行 —— listTracksByAlbum / listTracksByArtist / searchTracks / getTrackById 返回
struct TrackRow {
    int64_t     id = 0;
    std::string title;
    std::string artist_name;   // primary artist 名字；无则空
    int64_t     album_id = -1;
    std::string album_title;
    int         track_no = 0;
    int         disc_no = 0;
    int64_t     duration_ms = 0;
    int         year = 0;
    std::string genre;
    std::string codec;
    int         sample_rate = 0;
    int         channels = 0;
    int         bitrate = 0;
    int         has_local_file = 0;
    std::string file_path;     // 主文件路径（present=1 的第一个），无则 ""
    std::string work_key;
};

} // namespace core::library