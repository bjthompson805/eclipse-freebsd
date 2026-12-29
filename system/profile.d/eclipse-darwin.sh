# Eclipse FreeBSD: says at login if the darwin service is on without Darling.
case $- in
*i*)	[ ! -x /usr/local/libexec/darwin/login-hint ] || /usr/local/libexec/darwin/login-hint ;;
esac
