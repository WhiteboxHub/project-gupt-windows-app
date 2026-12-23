#pragma once

#include <string>

namespace gupt::core::network {

class SignalingHttpClient {
public:
    SignalingHttpClient(std::string host, unsigned short port);

    // Returns the response body, or an empty string when the request fails.
    std::string Get(const std::string& path) const;

private:
    std::string host_;
    unsigned short port_;
};

} // namespace gupt::core::network
