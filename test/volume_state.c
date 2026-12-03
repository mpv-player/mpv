#include "test/test_utils.h"
#include "misc/volume_state.h"

static void test_volume_state_line(const char *line, bool valid, double expected)
{
    double volume = -1;
    bool result = mp_parse_volume_state_line(line, &volume);

    assert_true(result == valid);
    if (valid)
        assert_float_equal(volume, expected, 1e-12);
}

int main(void)
{
    test_volume_state_line("0", true, 0);
    test_volume_state_line("100", true, 100);
    test_volume_state_line("1000", true, 1000);
    test_volume_state_line("50.25", true, 50.25);

    test_volume_state_line("-1", false, 0);
    test_volume_state_line("1000.01", false, 0);
    test_volume_state_line("100 garbage", false, 0);
    test_volume_state_line("100 ", false, 0);
    test_volume_state_line("nan", false, 0);
    test_volume_state_line("inf", false, 0);
    test_volume_state_line("1e999", false, 0);
    test_volume_state_line("", false, 0);

    return 0;
}
