#include "deribit/market.hpp"

#include <cassert>
#include <chrono>

namespace {
using namespace deribit;
using namespace std::chrono_literals;

void test_saturated_far_future_is_not_expired() {
    InstrumentMetadata instrument;
    instrument.expiration = TimePoint::max();

    // This is the representable result expected when a millisecond timestamp
    // cannot be converted to system_clock's finer-grained duration safely.
    assert(!instrument.expired(TimePoint{}));
    assert(!instrument.expired(TimePoint::max() - 1s));
    assert(instrument.expired(TimePoint::max()));
}

void test_normal_and_expired_dates() {
    const auto now = TimePoint{} + 12h;
    InstrumentMetadata instrument;

    instrument.expiration = now + 24h;
    assert(!instrument.expired(now));
    assert(!instrument.expired(now + 23h));
    assert(instrument.expired(now + 24h));
    assert(instrument.expired(now + 25h));

    instrument.expiration = now - 1h;
    assert(instrument.expired(now));

    instrument.expiration = TimePoint{};
    assert(!instrument.expired(now));
}

} // namespace

int main() {
    test_saturated_far_future_is_not_expired();
    test_normal_and_expired_dates();
    return 0;
}
