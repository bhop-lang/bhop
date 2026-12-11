/* Exercise cleanup on a stack that contains nonzero bytes. */
void prime_stack(void)
{
    volatile unsigned char bytes[32768];
    for (unsigned i = 0; i < sizeof bytes; i++)
        bytes[i] = 0xa5;
}
