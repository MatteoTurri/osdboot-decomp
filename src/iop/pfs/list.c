/* Circular doubly linked lists, whose head is a link of its own. */

#include "pfs.h"

/* Links item in after pos. */
void list_insert(list_t *pos, list_t *item)
{
	item->next = pos->next;
	item->prev = pos;
	item->next->prev = item;
	pos->next = item;
}

list_t *list_remove(list_t *item)
{
	item->prev->next = item->next;
	item->next->prev = item->prev;
	return item;
}

/* Unused. */
void list_foreach(list_t *head, void (*func)(list_t *))
{
	list_t *p;

	for (p = head->next; p != head; p = p->next) {
		func(p);
	}
}
