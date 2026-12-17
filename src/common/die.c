/* Zakończenie procesu po błędzie, którego nie da się obsłużyć (np. przy starcie). */
#include "die.h"

#include <stdio.h>
#include <stdlib.h>

/* Wypisuje what razem z opisem błędu z errno i kończy proces z kodem błędu. Nigdy nie wraca. */
_Noreturn void die(const char *what)
{
    perror(what);
    exit(EXIT_FAILURE);
}
