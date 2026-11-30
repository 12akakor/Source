/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT license.
 * SPDX-License-Identifier: MIT
 */
#ifndef BFS_NODE_SIZE_H
#define BFS_NODE_SIZE_H

#include <stdint.h>


/*!	A tree offset is always a multiple of the node size and a node must fit
	in one cached block. Check the size before it is used as a divisor.
*/
static inline bool
bfs_valid_node_size(uint32_t nodeSize)
{
	return nodeSize >= 512 && nodeSize <= 65536
		&& (nodeSize & (nodeSize - 1)) == 0;
}


#endif	// BFS_NODE_SIZE_H
