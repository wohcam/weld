#include <string_view>

import weld;

int main()
{
	return weld::version() == std::string_view(WELD_TEST_VERSION) ? 0 : 1;
}
