#include <pthread.h>
#include <pthread/qos.h>
#include <stdio.h>
#include <mach/mach.h>
#include <sys/resource.h>
static void show(const char *w)
{
	thread_extended_info_data_t x; mach_msg_type_number_t n = THREAD_EXTENDED_INFO_COUNT;
	kern_return_t kr = thread_info(mach_thread_self(), THREAD_EXTENDED_INFO, (thread_info_t)&x, &n);
	qos_class_t q = 0; int rel = 0; int r = pthread_get_qos_class_np(pthread_self(), &q, &rel);
	printf("tqos: %s kr %d curpri %d pri %d maxpri %d policy %d qos %#x rc %d self %#x\n", w, kr, x.pth_curpri, x.pth_priority, x.pth_maxpriority, x.pth_policy, q, r, qos_class_self());
}
static void *th(void *a) { show(a); return 0; }
int main(void)
{
	pthread_t t; pthread_attr_t a; pthread_attr_init(&a);
	show("main");
	int r = pthread_attr_set_qos_class_np(&a, QOS_CLASS_USER_INTERACTIVE, 0);
	printf("tqos: attr rc %d\n", r);
	pthread_create(&t, &a, th, "ui"); pthread_join(t, 0);
	r = pthread_attr_set_qos_class_np(&a, QOS_CLASS_BACKGROUND, 0);
	pthread_create(&t, &a, th, "bg"); pthread_join(t, 0);
	r = pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
	printf("tqos: self rc %d\n", r);
	show("self ui");
	return 0;
}
