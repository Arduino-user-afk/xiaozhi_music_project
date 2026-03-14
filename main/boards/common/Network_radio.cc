#include "Network_radio.h"

#include <algorithm>
#include <cctype>
#include <vector>

#include <cJSON.h>
#include <esp_log.h>

#include "board.h"

static const char* TAG = "NetworkRadio";

namespace {

bool ProbeHttpStreamUrl(const std::string& url, int* final_status_code = nullptr) {
    auto network = Board::GetInstance().GetNetwork();
    if (!network) {
        ESP_LOGE(TAG, "Network instance is null");
        return false;
    }

    auto http = network->CreateHttp(0);
    http->SetHeader("User-Agent", "ESP32-NetworkRadio/1.0");
    http->SetHeader("Accept", "*/*");
    http->SetHeader("Icy-MetaData", "0");
    http->SetHeader("Connection", "close");

    std::string current_url = url;
    if (!http->Open("GET", current_url)) {
        ESP_LOGW(TAG, "Probe open failed: %s", current_url.c_str());
        return false;
    }

    int status_code = http->GetStatusCode();
    int redirect_count = 0;
    const int max_redirects = 3;
    while ((status_code == 301 || status_code == 302 || status_code == 303 ||
            status_code == 307 || status_code == 308) && redirect_count < max_redirects) {
        std::string redirect_url = http->GetResponseHeader("Location");
        http->Close();
        if (redirect_url.empty()) {
            ESP_LOGW(TAG, "Probe redirect without Location: %s", current_url.c_str());
            return false;
        }
        current_url = redirect_url;
        redirect_count++;
        if (!http->Open("GET", current_url)) {
            ESP_LOGW(TAG, "Probe redirect open failed: %s", current_url.c_str());
            return false;
        }
        status_code = http->GetStatusCode();
    }

    if (final_status_code) {
        *final_status_code = status_code;
    }
    http->Close();
    return status_code == 200 || status_code == 206;
}

std::string BuildQingtingMp3FallbackUrl(const std::string& m3u8_url) {
    std::string live_id;
    const std::string live_marker = "/live/";
    size_t marker_pos = m3u8_url.find(live_marker);
    if (marker_pos != std::string::npos) {
        size_t id_begin = marker_pos + live_marker.size();
        size_t id_end = id_begin;
        while (id_end < m3u8_url.size() && std::isdigit(static_cast<unsigned char>(m3u8_url[id_end]))) {
            id_end++;
        }
        if (id_end > id_begin) {
            live_id = m3u8_url.substr(id_begin, id_end - id_begin);
        }
    }

    if (live_id.empty()) {
        size_t dot_pos = m3u8_url.find(".m3u8");
        if (dot_pos != std::string::npos) {
            size_t begin = dot_pos;
            while (begin > 0 && std::isdigit(static_cast<unsigned char>(m3u8_url[begin - 1]))) {
                begin--;
            }
            if (begin < dot_pos) {
                live_id = m3u8_url.substr(begin, dot_pos - begin);
            }
        }
    }

    if (live_id.empty()) {
        return "";
    }
    return "http://lhttp.qingting.fm/live/" + live_id + "/64k.mp3";
}

}  // namespace

NetworkRadio::NetworkRadio(Music* music) : music_(music), current_index_(-1), stations_({
    {"hj1", "怀集音乐之声", "http://lhttp.qingting.fm/live/4804/64k.mp3", "音乐台"},
    {"lg1", "两广之声音乐台", "http://lhttp.qingting.fm/live/20500149/64k.mp3", "音乐台"},
    {"sh2", "上海流行音乐LoveRadio", "http://lhttp.qingting.fm/live/273/64k.mp3", "音乐台"},
    {"js1", "江苏经典流行音乐", "http://lhttp.qingting.fm/live/4938/64k.mp3", "音乐台"},
    {"gd1", "广东音乐之声", "http://lhttp.qingting.fm/live/1260/64k.mp3", "音乐台"},
    {"sh3", "上海动感101", "http://lhttp.qingting.fm/live/274/64k.mp3", "音乐台"},
    {"qc1", "清晨音乐台", "http://lhttp.qingting.fm/live/4915/64k.mp3", "音乐台"},
    {"hb1", "河北音乐广播", "http://lhttp.qingting.fm/live/1649/64k.mp3", "音乐台"},
    {"hj2", "怀旧好声音", "http://lhttp.qingting.fm/live/1223/64k.mp3", "音乐台"},
    {"heb1", "哈尔滨音乐广播", "http://lhttp.qingting.fm/live/839/64k.mp3", "音乐台"},
    {"sz2", "苏州音乐广播", "http://lhttp.qingting.fm/live/2803/64k.mp3", "音乐台"},
    {"nd1", "959年代音乐怀旧好声音", "http://lhttp.qingting.fm/live/5021381/64k.mp3", "音乐台"},
    {"dt1", "动听音乐台", "http://lhttp.qingting.fm/live/5022107/64k.mp3", "音乐台"},
    {"jd1", "500首华语经典", "http://lhttp.qingting.fm/live/5022308/64k.mp3", "音乐台"},
    {"bj2", "北京音乐广播", "http://lhttp.qingting.fm/live/332/64k.mp3", "音乐台"},
    {"qc2", "954汽车音乐广播", "http://lhttp.qingting.fm/live/1936/64k.mp3", "音乐台"},
    {"sz3", "深圳飞扬971", "http://lhttp.qingting.fm/live/1271/64k.mp3", "音乐台"},
    {"gx1", "950广西音乐台", "http://lhttp.qingting.fm/live/4875/64k.mp3", "音乐台"},
    {"xm1", "厦门音乐广播", "http://lhttp.qingting.fm/live/1739/64k.mp3", "音乐台"},
    {"om1", "欧美音乐88.7", "http://lhttp.qingting.fm/live/15318703/64k.mp3", "音乐台"},
    {"wx1", "无锡音乐广播", "http://lhttp.qingting.fm/live/2779/64k.mp3", "音乐台"},
    {"sc1", "四川城市之音", "http://lhttp.qingting.fm/live/1111/64k.mp3", "音乐台"},
    {"sx1", "陕西音乐广播", "http://lhttp.qingting.fm/live/4873/64k.mp3", "音乐台"},
    {"ls1", "崂山921", "http://lhttp.qingting.fm/live/20212426/64k.mp3", "音乐台"},
    {"cs1", "长沙101.7城市之声", "http://lhttp.qingting.fm/live/4237/64k.mp3", "音乐台"},
    {"sh4", "上海经典947", "http://lhttp.qingting.fm/live/267/64k.mp3", "音乐台"},
    {"hb2", "湖北经典音乐广播", "http://lhttp.qingting.fm/live/1296/64k.mp3", "音乐台"},
    {"cd1", "成都年代音乐怀旧好声音", "http://lhttp.qingting.fm/live/20211686/64k.mp3", "音乐台"},
    {"sd1", "山东经典音乐广播", "http://lhttp.qingting.fm/live/20240/64k.mp3", "音乐台"},
    {"js2", "江苏音乐广播Play897", "http://lhttp.qingting.fm/live/4936/64k.mp3", "音乐台"},
    {"tj1", "天津TIKI 100.5", "http://lhttp.qingting.fm/live/20003/64k.mp3", "音乐台"},
    {"hz1", "杭州90.7", "http://lhttp.qingting.fm/live/15318146/64k.mp3", "音乐台"},
    {"cc1", "长春广播电视台 88.0", "http://lhttp.qingting.fm/live/4850/64k.mp3", "音乐台"},
    {"xh1", "星河音乐", "http://lhttp.qingting.fm/live/20210755/64k.mp3", "音乐台"},
    {"jx1", "江西音乐广播", "http://lhttp.qingting.fm/live/1802/64k.mp3", "音乐台"},
    {"gd2", "广东广播电视台珠江之声", "http://lhttp.qingting.fm/live/470/64k.mp3", "音乐台"},
    {"nmg1", "内蒙古音乐之声", "http://lhttp.qingting.fm/live/1886/64k.mp3", "音乐台"},
    {"cs2", "88.6长沙音乐广播", "http://lhttp.qingting.fm/live/20847/64k.mp3", "音乐台"},
    {"ct1", "楚天音乐广播", "http://lhttp.qingting.fm/live/1289/64k.mp3", "音乐台"},
    {"cq1", "重庆音乐广播", "http://lhttp.qingting.fm/live/647/64k.mp3", "音乐台"},
    {"nd2", "年代音乐1022", "http://lhttp.qingting.fm/live/20500066/64k.mp3", "音乐台"},
    {"wa1", "武安融媒综合广播", "http://lhttp.qingting.fm/live/5022474/64k.mp3", "音乐台"},
    {"nn1", "南宁经典1049", "http://lhttp.qingting.fm/live/20769/64k.mp3", "音乐台"},
    {"hz2", "惠州音乐广播", "http://lhttp.qingting.fm/live/5021523/64k.mp3", "音乐台"},
    {"hlj1", "黑龙江音乐广播", "http://lhttp.qingting.fm/live/4969/64k.mp3", "音乐台"},
    {"jx2", "嘉兴音乐广播", "http://lhttp.qingting.fm/live/1136/64k.mp3", "音乐台"},
    {"80h1", "80后音悦台", "http://lhttp.qingting.fm/live/20207761/64k.mp3", "音乐台"},
    {"jd2", "经典983电台", "http://lhttp.qingting.fm/live/20211575/64k.mp3", "音乐台"},
    {"xa1", "西安音乐广播", "http://lhttp.qingting.fm/live/1612/64k.mp3", "音乐台"},
    {"wh1", "武汉经典音乐广播", "http://lhttp.qingting.fm/live/1297/64k.mp3", "音乐台"},
    {"hj3", "怀旧音乐广播895", "http://lhttp.qingting.fm/live/20211619/64k.mp3", "音乐台"},
    {"dz1", "定州交通音乐广播", "http://lhttp.qingting.fm/live/20211638/64k.mp3", "音乐台"},
    {"ht1", "好听 1055", "http://lhttp.qingting.fm/live/4885/64k.mp3", "音乐台"},
    {"nt1", "南通音乐广播", "http://lhttp.qingting.fm/live/21275/64k.mp3", "音乐台"},
    {"wz1", "1003温州音乐之声", "http://lhttp.qingting.fm/live/1149/64k.mp3", "音乐台"},
    {"jn1", "济南音乐广播88.7", "http://lhttp.qingting.fm/live/1671/64k.mp3", "音乐台"},
    {"ja1", "就爱927 Love Radio", "http://lhttp.qingting.fm/live/1831/64k.mp3", "音乐台"},
    {"asia1", "AsiaFM 亚洲音乐台", "http://lhttp.qingting.fm/live/5022405/64k.mp3", "音乐台"},
    {"mg1", "89.3芒果音乐台", "http://lhttp.qingting.fm/live/4979/64k.mp3", "音乐台"},
    {"asia2", "亚洲音乐成都FM96.5", "http://lhttp.qingting.fm/live/4581/64k.mp3", "音乐台"},
    {"nice1", "1047 Nice FM", "http://lhttp.qingting.fm/live/20033/64k.mp3", "音乐台"},
    {"cz1", "常州音乐广播", "http://lhttp.qingting.fm/live/2799/64k.mp3", "音乐台"},
    {"asia3", "AsiaFM HD音乐台", "http://lhttp.qingting.fm/live/15318341/64k.mp3", "音乐台"},
    {"qz1", "FM102.2亲子智慧电台", "http://lhttp.qingting.fm/live/4930/64k.mp3", "音乐台"},
    {"cb1", "察布查尔FM99.5", "http://lhttp.qingting.fm/live/5022610/64k.mp3", "音乐台"},
    {"bt1", "包头汽车音乐广播", "http://lhttp.qingting.fm/live/1892/64k.mp3", "音乐台"},
    {"wj1", "吴江交通音乐广播", "http://lhttp.qingting.fm/live/5022050/64k.mp3", "音乐台"},
    {"dl1", "大连easy radio106.7", "http://lhttp.qingting.fm/live/1084/64k.mp3", "音乐台"},
    {"qd1", "青岛音乐体育广播", "http://lhttp.qingting.fm/live/1677/64k.mp3", "音乐台"},
    {"ts1", "唐山音乐广播", "http://lhttp.qingting.fm/live/4871/64k.mp3", "音乐台"},
    {"gz2", "贵州FM91.6音乐广播", "http://lhttp.qingting.fm/live/20067/64k.mp3", "音乐台"},
    {"lf1", "廊坊飞扬105", "http://lhttp.qingting.fm/live/20211678/64k.mp3", "音乐台"},
    {"xz1", "徐州音乐广播FM91.9", "http://lhttp.qingting.fm/live/4923/64k.mp3", "音乐台"},
    {"jx3", "江西潮台969", "http://lhttp.qingting.fm/live/20500092/64k.mp3", "音乐台"},
    {"jls1", "吉林市音乐广播", "http://lhttp.qingting.fm/live/20211679/64k.mp3", "音乐台"},
    {"bc1", "冰城1026哈尔滨古典音乐广播", "http://lhttp.qingting.fm/live/5022338/64k.mp3", "音乐台"},
    {"tz1", "台州音乐广播", "http://lhttp.qingting.fm/live/1144/64k.mp3", "音乐台"},
    {"lx1", "流行音乐广播999正青春", "http://lhttp.qingting.fm/live/20211620/64k.mp3", "音乐台"},
    {"yn1", "云南音乐广播", "http://lhttp.qingting.fm/live/1929/64k.mp3", "音乐台"},
    {"nb1", "宁波音乐广播私家车986", "http://lhttp.qingting.fm/live/1142/64k.mp3", "音乐台"},
    {"nx1", "宁夏音乐广播", "http://lhttp.qingting.fm/live/15318294/64k.mp3", "音乐台"},
    {"ay1", "安阳1008音乐广播", "http://lhttp.qingting.fm/live/2123/64k.mp3", "音乐台"},
    {"hk1", "海口WHIZRADIO音乐电台", "http://lhttp.qingting.fm/live/20010/64k.mp3", "音乐台"},
    {"hd1", "邯郸音乐广播", "http://lhttp.qingting.fm/live/4601/64k.mp3", "音乐台"},
    {"cz2", "沧州音乐广播FM103.6", "http://lhttp.qingting.fm/live/5021902/64k.mp3", "音乐台"},
    {"bz1", "FM93.0霸州汽车音乐广播", "http://lhttp.qingting.fm/live/20211658/64k.mp3", "音乐台"},
    {"bd1", "保定城市服务广播乐动1016", "http://lhttp.qingting.fm/live/20406/64k.mp3", "音乐台"},
    {"wf1", "潍坊982广播电台", "http://lhttp.qingting.fm/live/4865/64k.mp3", "音乐台"},
    {"90h1", "90后潮流音悦台", "http://lhttp.qingting.fm/live/20207760/64k.mp3", "音乐台"},
    {"sj1", "盛京FM105.6", "http://lhttp.qingting.fm/live/5022520/64k.mp3", "音乐台"},
    {"yc1", "100.7重庆永川之声", "http://lhttp.qingting.fm/live/20210236/64k.mp3", "音乐台"},
    {"wlmq1", "乌鲁木齐旅游音乐", "http://lhttp.qingting.fm/live/1920/64k.mp3", "音乐台"},
    {"xy1", "襄阳文化教育广播", "http://lhttp.qingting.fm/live/5057/64k.mp3", "音乐台"},
    {"bb1", "蚌埠广播电视台经典104.2", "http://lhttp.qingting.fm/live/20152/64k.mp3", "音乐台"}
}) {
}

std::string NetworkRadio::ToLowerAscii(const std::string& value) {
    std::string result = value;
    std::transform(result.begin(), result.end(), result.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return result;
}

bool NetworkRadio::PlayAt(size_t index) {
    if (!music_) {
        ESP_LOGE(TAG, "Music instance is null");
        return false;
    }
    if (index >= stations_.size()) {
        ESP_LOGW(TAG, "Station index out of range: %d", static_cast<int>(index));
        return false;
    }

    const auto& station = stations_[index];
    std::string play_url = station.url;

    // HLS m3u8 is not directly handled by the current MP3 decode path.
    // Try converting known Qingting m3u8 patterns to MP3 stream URLs.
    if (play_url.find(".m3u8") != std::string::npos) {
        std::string fallback_mp3_url = BuildQingtingMp3FallbackUrl(play_url);
        if (!fallback_mp3_url.empty()) {
            int fallback_status_code = 0;
            if (ProbeHttpStreamUrl(fallback_mp3_url, &fallback_status_code)) {
                ESP_LOGI(TAG, "Convert m3u8 to mp3 URL: %s -> %s", play_url.c_str(), fallback_mp3_url.c_str());
                play_url = fallback_mp3_url;
            } else {
                ESP_LOGW(TAG, "Converted mp3 URL unavailable (status=%d): %s",
                         fallback_status_code, fallback_mp3_url.c_str());
            }
        }

        if (play_url.find(".m3u8") != std::string::npos) {
            ESP_LOGW(TAG, "m3u8 stream currently requires HLS parser/proxy, skip station: %s",
                     station.name);
            return false;
        }
    }

    int probe_status_code = 0;
    if (!ProbeHttpStreamUrl(play_url, &probe_status_code)) {
        ESP_LOGE(TAG, "Station URL not reachable (status=%d): %s", probe_status_code, play_url.c_str());
        return false;
    }

    ESP_LOGI(TAG, "Play station: [%s] %s - %s", station.id, station.name, play_url.c_str());

    music_->SetNowPlayingTitle(station.name, true);

    if (!music_->StartStreaming(play_url)) {
        ESP_LOGE(TAG, "StartStreaming failed for station: %s", station.name);
        return false;
    }

    current_index_ = static_cast<int>(index);
    return true;
}

bool NetworkRadio::PlayByIndex(int index) {
    if (index < 0) {
        return false;
    }
    return PlayAt(static_cast<size_t>(index));
}

bool NetworkRadio::PlayById(const std::string& id) {
    if (id.empty()) {
        return false;
    }

    std::string target = ToLowerAscii(id);
    for (size_t i = 0; i < stations_.size(); ++i) {
        if (ToLowerAscii(stations_[i].id) == target) {
            return PlayAt(i);
        }
    }
    return false;
}

bool NetworkRadio::PlayByName(const std::string& name_or_keyword) {
    if (name_or_keyword.empty()) {
        return false;
    }

    auto normalize_for_match = [this](const std::string& value) -> std::string {
        std::string s = ToLowerAscii(value);
        const char* tokens[] = {
            " ", "\t", "\r", "\n", "-", "_",
            "电台", "广播", "音乐台", "音乐广播", "之声", "频道", "fm", "am"
        };

        for (const char* token : tokens) {
            std::string t = token;
            size_t pos = 0;
            while ((pos = s.find(t, pos)) != std::string::npos) {
                s.erase(pos, t.length());
            }
        }
        return s;
    };

    std::string target = normalize_for_match(name_or_keyword);
    for (size_t i = 0; i < stations_.size(); ++i) {
        std::string station_name = normalize_for_match(stations_[i].name);
        if (station_name.find(target) != std::string::npos || target.find(station_name) != std::string::npos) {
            return PlayAt(i);
        }
    }
    return false;
}

bool NetworkRadio::PlayNext() {
    if (stations_.empty()) {
        return false;
    }
    if (current_index_ < 0) {
        return PlayAt(0);
    }
    int next = (current_index_ + 1) % static_cast<int>(stations_.size());
    return PlayAt(static_cast<size_t>(next));
}

bool NetworkRadio::PlayPrev() {
    if (stations_.empty()) {
        return false;
    }
    if (current_index_ < 0) {
        return PlayAt(0);
    }
    int prev = current_index_ - 1;
    if (prev < 0) {
        prev = static_cast<int>(stations_.size()) - 1;
    }
    return PlayAt(static_cast<size_t>(prev));
}

bool NetworkRadio::Stop() {
    if (!music_) {
        return false;
    }
    return music_->StopStreaming();
}

std::string NetworkRadio::GetStationsJson(int limit) const {
    if (limit <= 0 || limit > static_cast<int>(stations_.size())) {
        limit = static_cast<int>(stations_.size());
    }

    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "success", true);
    cJSON_AddNumberToObject(root, "total", static_cast<int>(stations_.size()));
    cJSON_AddNumberToObject(root, "limit", limit);
    cJSON_AddNumberToObject(root, "currentIndex", current_index_);

    cJSON* list = cJSON_CreateArray();
    for (int i = 0; i < limit; ++i) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddNumberToObject(item, "index", i);
        cJSON_AddStringToObject(item, "id", stations_[i].id);
        cJSON_AddStringToObject(item, "name", stations_[i].name);
        cJSON_AddStringToObject(item, "url", stations_[i].url);
        cJSON_AddStringToObject(item, "type", stations_[i].type);
        cJSON_AddItemToArray(list, item);
    }
    cJSON_AddItemToObject(root, "stations", list);

    char* text = cJSON_PrintUnformatted(root);
    std::string json = text ? text : "{\"success\":false}";
    if (text) {
        cJSON_free(text);
    }
    cJSON_Delete(root);
    return json;
}

std::string NetworkRadio::GetCurrentStationJson() const {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "success", true);
    cJSON_AddNumberToObject(root, "currentIndex", current_index_);

    if (current_index_ >= 0 && current_index_ < static_cast<int>(stations_.size())) {
        const auto& station = stations_[current_index_];
        cJSON_AddStringToObject(root, "id", station.id);
        cJSON_AddStringToObject(root, "name", station.name);
        cJSON_AddStringToObject(root, "url", station.url);
        cJSON_AddStringToObject(root, "type", station.type);
    } else {
        cJSON_AddStringToObject(root, "name", "");
    }

    char* text = cJSON_PrintUnformatted(root);
    std::string json = text ? text : "{\"success\":false}";
    if (text) {
        cJSON_free(text);
    }
    cJSON_Delete(root);
    return json;
}
