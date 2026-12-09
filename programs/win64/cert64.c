/* cert64: CryptoAPI certificate chains from a 64-bit program (CertGetCertificateChain and the policy check)
 */
#include <stdio.h>
#include <windows.h>

#include <wincrypt.h> /* after windows.h */

int main(void)
{
    HCERTSTORE store = CertOpenSystemStoreA(0, "ROOT");
    if (!store) {
        printf("cert64: no ROOT store (%lu)\n", GetLastError());
        return 1;
    }
    int roots = 0, good = 0;
    PCCERT_CONTEXT c = NULL;
    while ((c = CertEnumCertificatesInStore(store, c)) != NULL && roots < 5) {
        roots++;
        CERT_CHAIN_PARA para = {sizeof(para)};
        PCCERT_CHAIN_CONTEXT chain = NULL;
        if (!CertGetCertificateChain(NULL, c, NULL, NULL, &para, 0, NULL, &chain)) {
            printf("cert64: no chain (%lx)\n", GetLastError());
            continue;
        }
        CERT_CHAIN_POLICY_PARA pp = {sizeof(pp)};
        CERT_CHAIN_POLICY_STATUS ps = {sizeof(ps)};
        BOOL ok = CertVerifyCertificateChainPolicy(CERT_CHAIN_POLICY_BASE, chain, &pp, &ps);
        PCCERT_CONTEXT leaf = chain->rgpChain[0]->rgpElement[0]->pCertContext;
        char name[128] = "";
        CertGetNameStringA(leaf, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, NULL, name, sizeof(name));
        printf("cert64: %s: %lu chain, %lu element(s), errors %lx, policy %d/%lx\n", name, chain->cChain,
               chain->rgpChain[0]->cElement, chain->TrustStatus.dwErrorStatus, ok, ps.dwError);
        good += ok && !ps.dwError && leaf->cbCertEncoded == c->cbCertEncoded;
        CertFreeCertificateChain(chain);
    }
    CertCloseStore(store, 0);
    printf("cert64: %d of %d roots check out\n", good, roots);
    return good == roots && roots ? 0 : 1;
}
