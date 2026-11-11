#include <weld/weld.hpp>

int main()
{
	return weld::version().empty() ? 1 : 0;
}
