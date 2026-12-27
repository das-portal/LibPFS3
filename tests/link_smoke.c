#include "pfs3.h"
#include <stdio.h>

int main(void)
{
    printf("libpfs3 %s: type(-3)=%s\n", PFS3_LINUX_VERSION, pfs3_type_name(-3));
    return 0;
}
