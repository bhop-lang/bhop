BHOP_RT_WEAK void bhop_frec_str(void *p)
{
    bhop_str_release(p);
}

/* Frees what a frame record holds: each owner whose flag is set, by the
 * table of its generated kfs_<fn>, which is data rather than code since
 * a long body's record holds thousands of owners. */
BHOP_RT_WEAK void bhop_frec_free(bhop_frec *r, const bhop_frdesc *d, uint32_t n)
{
    char *b = (char *)r;
    for (uint32_t i = 0; i < n; i++)
        if (*(bool *)(b + d[i].f))
            d[i].free(b + d[i].o);
}

BHOP_RT_WEAK void bhop_frec_push(bhop_frec *r)
{
    r->next = bhop_frecs;
    bhop_frecs = r;
}

BHOP_RT_WEAK void bhop_frec_pop(bhop_frec *r)
{
    bhop_frecs = r->next;
}

BHOP_RT_WEAK void bhop_cleanup_enter_fn(void)
{
    bhop_cleanup_depth++;
}

BHOP_RT_WEAK void bhop_cleanup_leave_fn(void)
{
    bhop_cleanup_depth--;
}
