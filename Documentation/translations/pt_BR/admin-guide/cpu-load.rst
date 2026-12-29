.. SPDX-License-Identifier: GPL-2.0

=============
Carga da CPU
=============

O Linux exporta diversas informações por meio de ``/proc/stat`` e
``/proc/uptime``, que ferramentas do espaço do usuário, como ``top(1)``,
utilizam para calcular o tempo médio que o sistema passou em determinado
estado, por exemplo::

    $ iostat
    Linux 2.6.18.3-exp (linmac)     02/20/2007

    avg-cpu:  %user   %nice %system %iowait  %steal   %idle
              10.01    0.00    2.92    5.44    0.00   81.63

    ...

Nesse caso, o sistema considera que, durante o período de amostragem
padrão, passou 10,01% do tempo executando tarefas no espaço do usuário,
2,92% no kernel e permaneceu ocioso durante 81,63% do tempo.

Na maioria dos casos, as informações de ``/proc/stat`` refletem a
realidade com bastante precisão. No entanto, devido à forma e ao momento
em que o kernel coleta esses dados, às vezes não se pode confiar neles.

Então, como essas informações são coletadas? Sempre que uma interrupção
do temporizador é sinalizada, o kernel verifica que tipo de tarefa
estava em execução naquele momento e incrementa o contador correspondente
ao tipo/estado dessa tarefa. O problema é que o sistema pode ter alternado
entre vários estados diversas vezes entre duas interrupções do
temporizador, mas o contador é incrementado apenas para o último estado.

Exemplo
-------

Imagine um sistema com uma única tarefa que consome ciclos de CPU
periodicamente da seguinte maneira::

     Linha do tempo entre duas interrupções do temporizador
    |--------------------------------------|
     ^                                    ^
     |_ algo começa a trabalhar           |
                                          |_ algo entra em suspensão
                                         (mas é despertado pouco depois)

Na situação acima, a carga do sistema será de 0% de acordo com
``/proc/stat`` (pois a interrupção do temporizador sempre ocorrerá
quando o sistema estiver executando a rotina de ociosidade), mas,
na realidade, a carga estará mais próxima de 99%.

É possível imaginar muitas outras situações em que esse comportamento
do kernel levará a informações bastante inconsistentes em ``/proc/stat``::


	/* gcc -o hog smallhog.c */
	#include <time.h>
	#include <limits.h>
	#include <signal.h>
	#include <sys/time.h>
	#define HIST 10

	static volatile sig_atomic_t stop;

	static void sighandler(int signr)
	{
		(void) signr;
		stop = 1;
	}

	static unsigned long hog (unsigned long niters)
	{
		stop = 0;
		while (!stop && --niters);
		return niters;
	}

	int main (void)
	{
		int i;
		struct itimerval it = {
			.it_interval = { .tv_sec = 0, .tv_usec = 1 },
			.it_value    = { .tv_sec = 0, .tv_usec = 1 } };
		sigset_t set;
		unsigned long v[HIST];
		double tmp = 0.0;
		unsigned long n;
		signal(SIGALRM, &sighandler);
		setitimer(ITIMER_REAL, &it, NULL);

		hog (ULONG_MAX);
		for (i = 0; i < HIST; ++i) v[i] = ULONG_MAX - hog(ULONG_MAX);
		for (i = 0; i < HIST; ++i) tmp += v[i];
		tmp /= HIST;
		n = tmp - (tmp / 3.0);

		sigemptyset(&set);
		sigaddset(&set, SIGALRM);

		for (;;) {
			hog(n);
			sigwait(&set, &i);
		}
		return 0;
	}


Referências
-----------

- https://lore.kernel.org/r/loom.20070212T063225-663@post.gmane.org
- Documentation/filesystems/proc.rst (1.8)


Agradecimentos
--------------

Con Kolivas, Pavel Machek
