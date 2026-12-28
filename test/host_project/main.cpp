#include <psi/sweater/sweater.hpp>

#include <atomic>

int main()
{
    psi::sweater::shop work_shop;
    std::atomic<unsigned> sum{ 0 };
    work_shop.spread_the_sweat( 1000, [ &sum ]( auto const begin, auto const end ) noexcept { sum += end - begin; } );
    return sum == 1000 ? 0 : 1;
}
