#ifndef NETWORK_RADIO_H
#define NETWORK_RADIO_H

#include <string>
#include <vector>

#include "music.h"

struct NetworkRadioStation {
    const char* id;
    const char* name;
    const char* url;
    const char* type;
};

class NetworkRadio {
public:
    explicit NetworkRadio(Music* music);

    bool PlayByIndex(int index);
    bool PlayById(const std::string& id);
    bool PlayByName(const std::string& name_or_keyword);
    bool PlayNext();
    bool PlayPrev();
    bool Stop();

    std::string GetStationsJson(int limit = 30) const;
    std::string GetCurrentStationJson() const;

    int GetCurrentIndex() const { return current_index_; }
    int GetStationCount() const { return static_cast<int>(stations_.size()); }

private:
    bool PlayAt(size_t index);
    static std::string ToLowerAscii(const std::string& value);

private:
    Music* music_;
    int current_index_;
    std::vector<NetworkRadioStation> stations_;
};

#endif // NETWORK_RADIO_H
