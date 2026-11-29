#include "tree_base.h"

#include "plain.h"

#ifdef TREE_DEBUG
#define TREE_CONFIGURATION 100
#else
#define TREE_CONFIGURATION 0
#endif

int tree_base_value(void) { return 10 + plain_value() + TREE_CONFIGURATION; }
