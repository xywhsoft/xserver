/*
 * xs3 udp 驱动示例：数据报回显。
 * 发送用 xrtNetUdpSendTo，对端地址取自报文 Remote 字段。
 */
#include <xsbase.h>

void EventDgram(XS_HostInfo* pHost, xnetudp* pUdp, const xnetudpmessage* pMsg)
{
	(void)pHost;
	/* 零长度是完整报文，截断的前缀不能作为原报文回显。 */
	if ( pMsg->Flags & XNET_UDP_MESSAGE_TRUNCATED ) return;
	(void)xrtNetUdpSendTo(pUdp, &pMsg->Remote, pMsg->Data, pMsg->Size);
}
