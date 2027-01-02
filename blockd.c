/* `dch --block provide`: a provider's helper, which owns the block's socket
** (block.h). */
#include "dtach.h"
#include "block.h"

int
block_provide_main(int argc, char **argv)
{
	(void)argc, (void)argv;
	puts("{\"error\":{\"code\":\"bad_request\",\"message\":\"not built yet\"}}");
	return 1;
}
