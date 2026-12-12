struct cx_ipeak_client;
static inline struct cx_ipeak_client *cx_ipeak_register(struct device_node *np, const char *name) { return ERR_PTR(-EOPNOTSUPP); }
static inline void cx_ipeak_unregister(struct cx_ipeak_client *client) {}
static inline int cx_ipeak_update(struct cx_ipeak_client *client, bool enabled) { return -EOPNOTSUPP; }
