// ThreadSanitizer flags asio::detail::conditionally_enabled_mutex's
// scoped_lock constructor when io_context::run() is called from more than
// one thread (our ExchangeServer/MarketDataServer io-thread-pool pattern).
// Confirmed upstream as a false positive, not a real race: the mutex's
// enabled_ flag is set once at construction and never mutated afterward, so
// reading it unlocked from another thread is safe -- TSan just can't prove
// that statically. See chriskohlhoff/asio#983 and boostorg/beast#1142.
extern "C" const char* __tsan_default_suppressions() {
    return "race:asio::detail::conditionally_enabled_mutex\n";
}
