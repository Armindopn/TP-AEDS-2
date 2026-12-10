/*
 * minidb.c - Mini banco de dados com indice em Arvore B persistente.
 *
 * Arquivos de um banco chamado "alunos":
 *   alunos.dat : registros de tamanho fixo (dados completos)
 *   alunos.idx : cabecalho + paginas da Arvore B (indice)
 *
 * Cada entrada do indice associa  chave (id)  ->  offset do registro no .dat.
 * Paginas referenciam filhos por NUMERO DE PAGINA (nunca por ponteiro de memoria).
 *
 * Compilar: gcc -Wall -Wextra -std=c11 -o minidb minidb.c
 * Executar: ./minidb            (ou ./minidb alunos para abrir um banco existente)
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <ctype.h>
#include <errno.h>

/* ------------------------------------------------------------------ */
/* Parametros da Arvore B                                              */
/* ------------------------------------------------------------------ */

#ifndef ORDEM
#define ORDEM 5                      /* maximo de filhos por pagina */
#endif
#if ORDEM < 3
#error "ORDEM deve ser >= 3"
#endif

#define MAX_CHAVES (ORDEM - 1)               /* acima disso ocorre overflow  */
#define MIN_CHAVES (((ORDEM + 1) / 2) - 1)   /* abaixo disso ocorre underflow */
#define NIL        (-1)                      /* "nenhuma pagina" / arvore vazia */

#define NOME_MAX   60
#define CURSO_MAX  60
#define MAGIC      "BTREEDB1"                /* exatamente 8 bytes */

/* ------------------------------------------------------------------ */
/* Estruturas em disco                                                 */
/* ------------------------------------------------------------------ */

/* Registro de tamanho fixo: permite UPDATE no proprio lugar. */
typedef struct {
    int id;                      /* chave do indice (nunca muda)        */
    int ativo;                   /* 1 = valido, 0 = removido logicamente */
    char    nome[NOME_MAX];
    char    curso[CURSO_MAX];
} Registro;

/* Cabecalho do .idx: tudo que e preciso para reabrir a arvore. */
typedef struct {
    char    magic[8];                /* identifica o formato do arquivo        */
    int ordem;                   /* ORDEM usada ao criar (validacao)       */
    int tam_pagina;              /* sizeof(Pagina) usado ao criar          */
    int raiz;                    /* numero da pagina raiz (NIL = vazia)    */
    int num_paginas;             /* paginas ja alocadas no arquivo         */
    int livre;                   /* inicio da lista de paginas liberadas   */
} Cabecalho;

/*
 * Pagina da Arvore B. Os vetores tem UMA posicao a mais que o maximo, para
 * permitir o overflow em memoria antes do split. Em disco, nunca fica gravada
 * uma pagina com mais de MAX_CHAVES chaves.
 */
typedef struct {
    int n;                       /* quantidade de chaves em uso            */
    int folha;                   /* 1 se for folha                         */
    int chaves[ORDEM];
    int offsets[ORDEM];          /* offsets[i] = posicao no .dat da chaves[i] */
    int filhos[ORDEM + 1];       /* numeros de pagina (NIL se folha)       */
} Pagina;

/* ------------------------------------------------------------------ */
/* Estado do banco aberto                                              */
/* ------------------------------------------------------------------ */

typedef struct {
    FILE     *dat;
    FILE     *idx;
    Cabecalho cab;                   /* copia em memoria do cabecalho          */
    int       aberto;
    long      leituras;              /* paginas lidas do .idx (estatistica)    */
    long      escritas;              /* paginas gravadas no .idx               */
} Banco;

static int g_trace = 1;              /* imprime eventos estruturais da arvore  */
#define TRACE(...) do { if (g_trace) printf(__VA_ARGS__); } while (0)

static void die(const char *msg) {
    fprintf(stderr, "Erro fatal: %s\n", msg);
    exit(EXIT_FAILURE);
}

/* ================================================================== */
/* 1. E/S de paginas e cabecalho                                       */
/* ================================================================== */

/* A pagina numero N fica logo depois do cabecalho, em posicao fixa. */
static long pos_pagina(int num) {
    return (long)sizeof(Cabecalho) + (long)num * (long)sizeof(Pagina);
}

static void salvar_cabecalho(Banco *db) {
    fseek(db->idx, 0, SEEK_SET);
    if (fwrite(&db->cab, sizeof(Cabecalho), 1, db->idx) != 1) die("gravar cabecalho");
    fflush(db->idx);
}

static void ler_pagina(Banco *db, int num, Pagina *p) {
    fseek(db->idx, pos_pagina(num), SEEK_SET);
    if (fread(p, sizeof(Pagina), 1, db->idx) != 1) die("ler pagina do indice");
    db->leituras++;
}

/* Deixa a pagina "limpa" (lixo zerado, filhos nao usados = NIL) antes de gravar. */
static void normalizar(Pagina *p) {
    for (int i = p->n; i < ORDEM; i++) { p->chaves[i] = 0; p->offsets[i] = 0; }
    for (int i = p->folha ? 0 : p->n + 1; i <= ORDEM; i++) p->filhos[i] = NIL;
}

static void escrever_pagina(Banco *db, int num, Pagina *p) {
    normalizar(p);
    fseek(db->idx, pos_pagina(num), SEEK_SET);
    if (fwrite(p, sizeof(Pagina), 1, db->idx) != 1) die("gravar pagina do indice");
    fflush(db->idx);
    db->escritas++;
}

static void pagina_vazia(Pagina *p, int folha) {
    memset(p, 0, sizeof(Pagina));
    p->folha = folha;
    for (int i = 0; i <= ORDEM; i++) p->filhos[i] = NIL;
}

/* Reaproveita uma pagina da lista de livres ou aumenta o arquivo. */
static int alocar_pagina(Banco *db) {
    if (db->cab.livre != NIL) {
        int num = db->cab.livre;
        Pagina p;
        ler_pagina(db, num, &p);
        db->cab.livre = p.filhos[0];           /* proxima livre da lista */
        return num;
    }
    return db->cab.num_paginas++;
}

/* Pagina liberada (concatenacao): entra na lista; filhos[0] guarda a proxima. */
static void liberar_pagina(Banco *db, int num) {
    Pagina p;
    pagina_vazia(&p, 0);
    p.filhos[0] = db->cab.livre;
    db->cab.livre = num;
    escrever_pagina(db, num, &p);
}

/* ================================================================== */
/* 2. E/S de registros no .dat                                         */
/* ================================================================== */

static int ler_registro(Banco *db, int off, Registro *r) {
    if (fseek(db->dat, off, SEEK_SET) != 0) return 0;
    return fread(r, sizeof(Registro), 1, db->dat) == 1;
}

static int escrever_registro(Banco *db, int off, const Registro *r) {
    if (fseek(db->dat, off, SEEK_SET) != 0) return 0;
    if (fwrite(r, sizeof(Registro), 1, db->dat) != 1) return 0;
    fflush(db->dat);
    return 1;
}

/* Acrescenta no fim do .dat e devolve o offset onde foi gravado. */
static int anexar_registro(Banco *db, const Registro *r) {
    fseek(db->dat, 0, SEEK_END);
    long pos = ftell(db->dat);
    if (pos < 0 || pos > INT_MAX - (long)sizeof(Registro)) die("arquivo de dados excede o limite de offsets (int)");
    int off = (int)pos;
    if (fwrite(r, sizeof(Registro), 1, db->dat) != 1) die("gravar registro");
    fflush(db->dat);
    return off;
}

/* ================================================================== */
/* 3. Busca                                                            */
/* ================================================================== */

/*
 * Desce da raiz ate achar a chave ou chegar numa folha.
 * Retorna o offset no .dat, ou -1 se a chave nao existe.
 * Se 'trace' != 0, imprime o caminho percorrido.
 */
static int buscar(Banco *db, int chave, int trace) {
    int pag = db->cab.raiz, primeiro = 1;
    if (trace) printf("  Caminho: ");

    while (pag != NIL) {
        Pagina p;
        ler_pagina(db, pag, &p);
        if (trace) { printf("%sP%d", primeiro ? "" : " -> ", pag); primeiro = 0; }

        int i = 0;
        while (i < p.n && chave > p.chaves[i]) i++;      /* 1a chave >= chave */

        if (i < p.n && p.chaves[i] == chave) {
            if (trace) printf(" (chave na posicao %d)\n", i);
            return p.offsets[i];
        }
        if (p.folha) break;                              /* nao ha onde descer */
        pag = p.filhos[i];                               /* desce pelo intervalo certo */
    }
    if (trace) printf("%s(chave nao encontrada)\n", primeiro ? "" : " ");
    return -1;
}

/* ================================================================== */
/* 4. Insercao (overflow -> split -> promocao -> propagacao)           */
/* ================================================================== */

typedef struct {
    int chave;                   /* chave promovida                          */
    int offset;                  /* offset dessa chave no .dat               */
    int dir;                     /* pagina nova (metade direita do split)    */
} Promocao;

/*
 * Insere na subarvore de 'num'. Retorna 1 se esta pagina sofreu split; nesse
 * caso 'prom' descreve o que o pai precisa inserir. Retorna 0 caso contrario.
 */
static int inserir_rec(Banco *db, int num, int chave, int off, Promocao *prom) {
    Pagina p;
    ler_pagina(db, num, &p);

    int i = 0;
    while (i < p.n && chave > p.chaves[i]) i++;          /* posicao de insercao */

    if (p.folha) {
        /* insercao ordenada: desloca as maiores para a direita */
        for (int j = p.n; j > i; j--) {
            p.chaves[j]  = p.chaves[j - 1];
            p.offsets[j] = p.offsets[j - 1];
        }
        p.chaves[i] = chave;
        p.offsets[i] = off;
        p.n++;
    } else {
        Promocao pf;
        if (!inserir_rec(db, p.filhos[i], chave, off, &pf))
            return 0;                                    /* filho absorveu: acabou */

        /* o filho dividiu: a chave promovida entra aqui na posicao i,
         * e o novo filho (metade direita) fica logo a sua direita (i+1) */
        for (int j = p.n; j > i; j--) {
            p.chaves[j]  = p.chaves[j - 1];
            p.offsets[j] = p.offsets[j - 1];
        }
        for (int j = p.n + 1; j > i + 1; j--)
            p.filhos[j] = p.filhos[j - 1];
        p.chaves[i]  = pf.chave;
        p.offsets[i] = pf.offset;
        p.filhos[i + 1] = pf.dir;
        p.n++;
    }

    if (p.n <= MAX_CHAVES) {                             /* cabe: sem overflow */
        escrever_pagina(db, num, &p);
        return 0;
    }

    /* OVERFLOW (p.n == ORDEM): divide em duas paginas e promove a mediana */
    int meio = p.n / 2;
    int novo = alocar_pagina(db);
    Pagina q;
    pagina_vazia(&q, p.folha);

    q.n = p.n - meio - 1;                                /* metade direita */
    for (int j = 0; j < q.n; j++) {
        q.chaves[j]  = p.chaves[meio + 1 + j];
        q.offsets[j] = p.offsets[meio + 1 + j];
    }
    if (!p.folha)
        for (int j = 0; j <= q.n; j++)
            q.filhos[j] = p.filhos[meio + 1 + j];

    prom->chave  = p.chaves[meio];                       /* mediana sobe */
    prom->offset = p.offsets[meio];
    prom->dir    = novo;
    p.n = meio;                                          /* metade esquerda */

    TRACE("  [overflow] pagina %d excedeu %d chaves -> split: chave %d promovida, "
          "nova pagina %d\n", num, MAX_CHAVES, prom->chave, novo);

    escrever_pagina(db, num, &p);
    escrever_pagina(db, novo, &q);
    return 1;
}

static void btree_inserir(Banco *db, int chave, int off) {
    if (db->cab.raiz == NIL) {                           /* arvore vazia */
        int num = alocar_pagina(db);
        Pagina p;
        pagina_vazia(&p, 1);
        p.n = 1;
        p.chaves[0] = chave;
        p.offsets[0] = off;
        escrever_pagina(db, num, &p);
        db->cab.raiz = num;
        salvar_cabecalho(db);
        return;
    }

    Promocao prom;
    if (inserir_rec(db, db->cab.raiz, chave, off, &prom)) {
        /* a propria raiz dividiu: cria nova raiz -> altura aumenta */
        int nova = alocar_pagina(db);
        Pagina r;
        pagina_vazia(&r, 0);
        r.n = 1;
        r.chaves[0]  = prom.chave;
        r.offsets[0] = prom.offset;
        r.filhos[0]  = db->cab.raiz;
        r.filhos[1]  = prom.dir;
        escrever_pagina(db, nova, &r);
        TRACE("  [nova raiz] pagina %d criada com a chave %d; altura da arvore aumentou\n",
              nova, prom.chave);
        db->cab.raiz = nova;
    }
    salvar_cabecalho(db);
}

/* ================================================================== */
/* 5. Remocao (underflow -> redistribuicao / concatenacao -> propagacao)*/
/* ================================================================== */

/* Menor chave da subarvore (sempre na folha mais a esquerda): o SUCESSOR. */
static void menor_chave(Banco *db, int num, int *chave, int *off) {
    Pagina p;
    for (;;) {
        ler_pagina(db, num, &p);
        if (p.folha) break;
        num = p.filhos[0];
    }
    *chave = p.chaves[0];
    *off = p.offsets[0];
}

/*
 * CONCATENACAO: funde filhos[i] (L) e filhos[i+1] (R) numa so pagina, trazendo
 * para o meio a chave separadora do pai. O pai perde uma chave e um filho.
 * So e chamada quando L e R juntos cabem em uma pagina.
 */
static void concatenar(Banco *db, Pagina *pai, int i, Pagina *L, Pagina *R,
                       int num_l, int num_r) {
    TRACE("  [concatenacao] paginas %d e %d fundidas em %d (chave %d desceu do pai); "
          "pagina %d liberada\n", num_l, num_r, num_l, pai->chaves[i], num_r);

    L->chaves[L->n]  = pai->chaves[i];                   /* separador desce */
    L->offsets[L->n] = pai->offsets[i];
    for (int j = 0; j < R->n; j++) {
        L->chaves[L->n + 1 + j]  = R->chaves[j];
        L->offsets[L->n + 1 + j] = R->offsets[j];
    }
    if (!L->folha)
        for (int j = 0; j <= R->n; j++)
            L->filhos[L->n + 1 + j] = R->filhos[j];
    L->n += 1 + R->n;

    /* fecha o buraco no pai: some a chave i e o ponteiro para R (i+1) */
    for (int j = i; j < pai->n - 1; j++) {
        pai->chaves[j]  = pai->chaves[j + 1];
        pai->offsets[j] = pai->offsets[j + 1];
    }
    for (int j = i + 1; j < pai->n; j++)
        pai->filhos[j] = pai->filhos[j + 1];
    pai->n--;

    escrever_pagina(db, num_l, L);
    liberar_pagina(db, num_r);
}

/*
 * Verifica se pai->filhos[idx] sofreu UNDERFLOW (menos que MIN_CHAVES) e, se
 * sim, corrige: primeiro tenta REDISTRIBUIR com um irmao que tenha chave
 * sobrando (rotacao pelo pai); se nenhum tiver, CONCATENA.
 * Retorna 1 se o pai foi modificado (e portanto precisa ser regravado).
 * Se a concatenacao fizer o pai cair abaixo do minimo, o proprio chamador do
 * pai detecta isso ao voltar da recursao: e assim que o underflow se propaga.
 */
static int tratar_filho(Banco *db, Pagina *pai, int idx) {
    int num_c = pai->filhos[idx];
    Pagina c, esq, dir;
    ler_pagina(db, num_c, &c);
    if (c.n >= MIN_CHAVES) return 0;

    TRACE("  [underflow] pagina %d ficou com %d chave(s) (minimo %d)\n",
          num_c, c.n, MIN_CHAVES);

    int num_e = NIL, num_d = NIL;
    memset(&esq, 0, sizeof esq);
    memset(&dir, 0, sizeof dir);
    if (idx > 0)      { num_e = pai->filhos[idx - 1]; ler_pagina(db, num_e, &esq); }
    if (idx < pai->n) { num_d = pai->filhos[idx + 1]; ler_pagina(db, num_d, &dir); }

    /* --- redistribuicao com o irmao ESQUERDO (rotacao a direita) --- */
    if (num_e != NIL && esq.n > MIN_CHAVES) {
        for (int j = c.n; j > 0; j--) {
            c.chaves[j]  = c.chaves[j - 1];
            c.offsets[j] = c.offsets[j - 1];
        }
        if (!c.folha)
            for (int j = c.n + 1; j > 0; j--) c.filhos[j] = c.filhos[j - 1];

        c.chaves[0]  = pai->chaves[idx - 1];             /* separador desce       */
        c.offsets[0] = pai->offsets[idx - 1];
        if (!c.folha) c.filhos[0] = esq.filhos[esq.n];   /* e leva o filho junto  */
        pai->chaves[idx - 1]  = esq.chaves[esq.n - 1];   /* ultima do irmao sobe  */
        pai->offsets[idx - 1] = esq.offsets[esq.n - 1];
        esq.n--;
        c.n++;

        TRACE("  [redistribuicao] pagina %d recebeu uma chave do irmao esquerdo "
              "(pagina %d) via pai; nova separadora = %d\n",
              num_c, num_e, pai->chaves[idx - 1]);
        escrever_pagina(db, num_e, &esq);
        escrever_pagina(db, num_c, &c);
        return 1;
    }

    /* --- redistribuicao com o irmao DIREITO (rotacao a esquerda) --- */
    if (num_d != NIL && dir.n > MIN_CHAVES) {
        c.chaves[c.n]  = pai->chaves[idx];               /* separador desce       */
        c.offsets[c.n] = pai->offsets[idx];
        if (!c.folha) c.filhos[c.n + 1] = dir.filhos[0];
        pai->chaves[idx]  = dir.chaves[0];               /* 1a do irmao sobe      */
        pai->offsets[idx] = dir.offsets[0];

        for (int j = 1; j < dir.n; j++) {
            dir.chaves[j - 1]  = dir.chaves[j];
            dir.offsets[j - 1] = dir.offsets[j];
        }
        if (!dir.folha)
            for (int j = 1; j <= dir.n; j++) dir.filhos[j - 1] = dir.filhos[j];
        dir.n--;
        c.n++;

        TRACE("  [redistribuicao] pagina %d recebeu uma chave do irmao direito "
              "(pagina %d) via pai; nova separadora = %d\n",
              num_c, num_d, pai->chaves[idx]);
        escrever_pagina(db, num_d, &dir);
        escrever_pagina(db, num_c, &c);
        return 1;
    }

    /* --- nenhum irmao pode ceder: concatenacao --- */
    if (num_e != NIL) concatenar(db, pai, idx - 1, &esq, &c, num_e, num_c);
    else              concatenar(db, pai, idx,     &c, &dir, num_c, num_d);
    return 1;
}

/*
 * Remove 'chave' da subarvore de 'num'. Retorna 1 se removeu, 0 se nao achou.
 * Nao verifica underflow da propria pagina 'num': isso e feito pelo PAI, depois
 * que a chamada recursiva retorna (por isso a correcao sobe nivel a nivel).
 */
static int remover_rec(Banco *db, int num, int chave) {
    Pagina p;
    ler_pagina(db, num, &p);

    int i = 0;
    while (i < p.n && chave > p.chaves[i]) i++;
    int achou = (i < p.n && p.chaves[i] == chave);

    if (p.folha) {
        if (!achou) return 0;
        for (int j = i + 1; j < p.n; j++) {              /* remocao simples na folha */
            p.chaves[j - 1]  = p.chaves[j];
            p.offsets[j - 1] = p.offsets[j];
        }
        p.n--;
        escrever_pagina(db, num, &p);
        return 1;
    }

    int idx_filho, alterou = 0;
    if (achou) {
        /* chave em pagina INTERNA: troca pelo sucessor (menor chave da subarvore
         * direita) e passa a remover o sucessor la embaixo, numa folha */
        int sk;
        int so;
        menor_chave(db, p.filhos[i + 1], &sk, &so);
        TRACE("  [pagina interna] chave %d substituida pelo sucessor %d\n", chave, sk);
        p.chaves[i]  = sk;
        p.offsets[i] = so;
        chave = sk;
        idx_filho = i + 1;
        alterou = 1;
    } else {
        idx_filho = i;
    }

    if (!remover_rec(db, p.filhos[idx_filho], chave))
        return 0;

    if (tratar_filho(db, &p, idx_filho)) alterou = 1;
    if (alterou) escrever_pagina(db, num, &p);
    return 1;
}

static int btree_remover(Banco *db, int chave) {
    if (db->cab.raiz == NIL) return 0;
    if (!remover_rec(db, db->cab.raiz, chave)) return 0;

    /* a raiz pode ter ficado sem chaves (uma concatenacao levou a ultima) */
    Pagina r;
    ler_pagina(db, db->cab.raiz, &r);
    if (r.n == 0) {
        int antiga = db->cab.raiz;
        db->cab.raiz = r.folha ? NIL : r.filhos[0];      /* unico filho vira raiz */
        liberar_pagina(db, antiga);
        if (r.folha) TRACE("  [arvore vazia] ultima chave removida\n");
        else TRACE("  [raiz reduzida] pagina %d ficou vazia; nova raiz = pagina %d; "
                   "altura da arvore diminuiu\n", antiga, db->cab.raiz);
    }
    salvar_cabecalho(db);
    return 1;
}

/* ================================================================== */
/* 6. Abrir / criar / fechar banco                                     */
/* ================================================================== */

/* Retorna 1 = aberto; 0 = nao existe; -1 = arquivos invalidos. */
static int abrir_banco(Banco *db, const char *nome) {
    char pd[256], pi[256];
    snprintf(pd, sizeof pd, "%s.dat", nome);
    snprintf(pi, sizeof pi, "%s.idx", nome);

    FILE *d = fopen(pd, "r+b");
    FILE *x = fopen(pi, "r+b");
    if (!d || !x) {
        if (d) fclose(d);
        if (x) fclose(x);
        return 0;
    }

    Cabecalho c;
    if (fread(&c, sizeof c, 1, x) != 1 || memcmp(c.magic, MAGIC, 8) != 0) {
        printf("Erro: '%s' nao e um arquivo de indice valido.\n", pi);
        fclose(d); fclose(x);
        return -1;
    }
    if (c.ordem != ORDEM || c.tam_pagina != (int)sizeof(Pagina)) {
        printf("Erro: indice criado com ORDEM=%d / pagina=%d bytes; este programa usa "
               "ORDEM=%d / %d bytes.\n", c.ordem, c.tam_pagina, ORDEM, (int)sizeof(Pagina));
        fclose(d); fclose(x);
        return -1;
    }

    db->dat = d;
    db->idx = x;
    db->cab = c;                                         /* raiz recuperada do cabecalho */
    db->aberto = 1;
    db->leituras = db->escritas = 0;
    return 1;
}

static int criar_banco(Banco *db, const char *nome) {
    char pd[256], pi[256];
    snprintf(pd, sizeof pd, "%s.dat", nome);
    snprintf(pi, sizeof pi, "%s.idx", nome);

    FILE *d = fopen(pd, "w+b");
    FILE *x = fopen(pi, "w+b");
    if (!d || !x) {
        if (d) fclose(d);
        if (x) fclose(x);
        return 0;
    }

    memset(&db->cab, 0, sizeof db->cab);
    memcpy(db->cab.magic, MAGIC, 8);
    db->cab.ordem       = ORDEM;
    db->cab.tam_pagina  = (int)sizeof(Pagina);
    db->cab.raiz        = NIL;                           /* arvore vazia */
    db->cab.num_paginas = 0;
    db->cab.livre       = NIL;

    db->dat = d;
    db->idx = x;
    db->aberto = 1;
    db->leituras = db->escritas = 0;
    salvar_cabecalho(db);
    return 1;
}

static void fechar_banco(Banco *db) {
    if (!db->aberto) return;
    salvar_cabecalho(db);
    fclose(db->dat);
    fclose(db->idx);
    db->aberto = 0;
}

/* ================================================================== */
/* 7. Utilitarios de comando                                           */
/* ================================================================== */

static int igual_ci(const char *a, const char *b) {
    while (*a && *b) {
        if (toupper((unsigned char)*a) != toupper((unsigned char)*b)) return 0;
        a++; b++;
    }
    return *a == *b;
}

/*
 * Divide a linha em palavras, tratando "texto entre aspas" como UMA palavra
 * (sem as aspas). Modifica a linha. Retorna a quantidade ou -1 em erro.
 */
static int tokenizar(char *s, char *tok[], int max) {
    int n = 0;
    while (*s) {
        while (isspace((unsigned char)*s)) s++;
        if (!*s) break;
        if (n >= max) return -1;
        if (*s == '"') {
            tok[n++] = ++s;
            while (*s && *s != '"') s++;
            if (!*s) return -1;                          /* aspas nao fechadas */
            *s++ = '\0';
        } else {
            tok[n++] = s;
            while (*s && !isspace((unsigned char)*s)) s++;
            if (*s) *s++ = '\0';
        }
    }
    return n;
}

static int parse_int(const char *s, int *out) {
    char *fim;
    errno = 0;
    long v = strtol(s, &fim, 10);
    if (fim == s || *fim != '\0' || errno != 0 || v < INT_MIN || v > INT_MAX) return 0;
    *out = (int)v;
    return 1;
}

/* Copia truncando; retorna 1 se precisou truncar. */
static int copiar_str(char *dst, const char *src, size_t cap) {
    size_t len = strlen(src);
    size_t n = len < cap - 1 ? len : cap - 1;
    memset(dst, 0, cap);
    memcpy(dst, src, n);
    return len > n;
}

static int exige_banco(const Banco *db) {
    if (!db->aberto) {
        printf("Nenhum banco aberto. Use CREATE <nome> ou OPEN <nome>.\n");
        return 0;
    }
    return 1;
}

/* ================================================================== */
/* 8. Comandos do pseudo-SQL                                           */
/* ================================================================== */

static void cmd_create(Banco *db, const char *nome, int somente_abrir) {
    if (strlen(nome) > 100) { printf("Nome muito longo.\n"); return; }
    if (db->aberto) fechar_banco(db);

    int r = abrir_banco(db, nome);
    if (r == 1) { printf("Banco '%s' aberto (dados preservados).\n", nome); return; }
    if (r == -1) return;
    if (somente_abrir) { printf("Banco '%s' nao existe. Use CREATE %s.\n", nome, nome); return; }

    if (!criar_banco(db, nome)) { printf("Erro ao criar os arquivos de '%s'.\n", nome); return; }
    printf("Banco '%s' criado: %s.dat e %s.idx (ORDEM=%d).\n", nome, nome, nome, ORDEM);
}

static void cmd_insert(Banco *db, char *tok[], int n) {
    if (n != 4) { printf("Uso: INSERT <id> \"<nome>\" \"<curso>\"\n"); return; }
    int id;
    if (!parse_int(tok[1], &id)) { printf("Erro: id invalido '%s'.\n", tok[1]); return; }

    /* 1-2. impede chave duplicada (consulta o INDICE, nao o .dat) */
    if (buscar(db, id, 0) >= 0) {
        printf("Erro: ja existe registro com id %d.\n", id);
        return;
    }

    Registro r;
    memset(&r, 0, sizeof r);
    r.id = id;
    r.ativo = 1;
    int t1 = copiar_str(r.nome, tok[2], NOME_MAX);
    int t2 = copiar_str(r.curso, tok[3], CURSO_MAX);
    if (t1 || t2) printf("Aviso: texto truncado (nome <= %d, curso <= %d bytes).\n",
                         NOME_MAX - 1, CURSO_MAX - 1);

    int off = anexar_registro(db, &r);               /* 3-4. grava e obtem offset */
    btree_inserir(db, id, off);                          /* 5-6. indexa              */
    printf("Registro %d inserido (offset %d no .dat).\n", id, off);
}

static void imprimir_registro(const Registro *r) {
    printf("  ID: %d | Nome: %s | Curso: %s\n", r->id, r->nome, r->curso);
}

static void cmd_select(Banco *db, char *tok[], int n) {
    if (n != 2) { printf("Uso: SELECT <id>\n"); return; }
    int id;
    if (!parse_int(tok[1], &id)) { printf("Erro: id invalido '%s'.\n", tok[1]); return; }

    db->leituras = 0;
    int off = buscar(db, id, 1);                     /* busca PELA arvore */
    if (off < 0) {
        printf("Registro %d nao encontrado.\n", id);
        return;
    }
    Registro r;
    if (!ler_registro(db, off, &r) || r.id != id || !r.ativo) {
        printf("Erro: indice inconsistente com o arquivo de dados (id %d).\n", id);
        return;
    }
    printf("  Offset no .dat: %d\n", off);
    imprimir_registro(&r);
    printf("  (paginas do indice lidas: %ld; registro lido direto no offset)\n", db->leituras);
}

static void cmd_update(Banco *db, char *tok[], int n) {
    if (n != 4) { printf("Uso: UPDATE <id> \"<novo_nome>\" \"<novo_curso>\"\n"); return; }
    int id;
    if (!parse_int(tok[1], &id)) { printf("Erro: id invalido '%s'.\n", tok[1]); return; }

    int off = buscar(db, id, 0);
    if (off < 0) { printf("Registro %d nao encontrado; nenhuma alteracao feita.\n", id); return; }

    Registro r;
    if (!ler_registro(db, off, &r)) { printf("Erro ao ler o registro.\n"); return; }
    int t1 = copiar_str(r.nome, tok[2], NOME_MAX);       /* id NAO e alterado */
    int t2 = copiar_str(r.curso, tok[3], CURSO_MAX);
    if (t1 || t2) printf("Aviso: texto truncado.\n");
    if (!escrever_registro(db, off, &r)) { printf("Erro ao gravar o registro.\n"); return; }
    printf("Registro %d atualizado (offset %d).\n", id, off);
}

static void cmd_delete(Banco *db, char *tok[], int n) {
    if (n != 2) { printf("Uso: DELETE <id>\n"); return; }
    int id;
    if (!parse_int(tok[1], &id)) { printf("Erro: id invalido '%s'.\n", tok[1]); return; }

    int off = buscar(db, id, 0);                     /* 1. localiza pela arvore */
    if (off < 0) { printf("Registro %d nao encontrado.\n", id); return; }

    btree_remover(db, id);                               /* 2-3. remove do indice   */

    Registro r;                                          /* 4. remocao logica no .dat */
    if (ler_registro(db, off, &r)) {
        r.ativo = 0;
        escrever_registro(db, off, &r);
    }
    printf("Registro %d removido.\n", id);
}

static void cmd_list(Banco *db) {
    rewind(db->dat);
    Registro r;
    long total = 0;
    printf("  %-8s %-30s %s\n", "ID", "Nome", "Curso");
    while (fread(&r, sizeof r, 1, db->dat) == 1) {       /* leitura sequencial permitida */
        if (!r.ativo) continue;
        printf("  %-8d %-30s %s\n", r.id, r.nome, r.curso);
        total++;
    }
    printf("  (%ld registro(s) ativo(s))\n", total);
}

static void print_lista_int(const int *v, int n) {
    printf("[");
    for (int i = 0; i < n; i++) printf("%s%d", i ? " " : "", v[i]);
    printf("]");
}

static void cmd_show_index(Banco *db) {
    if (db->cab.raiz == NIL) { printf("Indice vazio (arvore sem paginas).\n"); return; }

    printf("Raiz: pagina %d | ORDEM %d (max %d, min %d chaves por pagina) | "
           "paginas alocadas: %d\n", db->cab.raiz, ORDEM, MAX_CHAVES, MIN_CHAVES,
           db->cab.num_paginas);

    /* percurso em largura (por nivel) usando fila de numeros de pagina */
    int cap = db->cab.num_paginas;
    int *fila  = malloc(sizeof(int) * cap);
    int *nivel = malloc(sizeof(int) * cap);
    if (!fila || !nivel) die("memoria");
    int ini = 0, fim = 0, nivel_atual = -1;
    fila[fim] = db->cab.raiz; nivel[fim] = 0; fim++;

    while (ini < fim) {
        int num = fila[ini], niv = nivel[ini];
        ini++;
        Pagina p;
        ler_pagina(db, num, &p);

        if (niv != nivel_atual) {
            printf("\n--- Nivel %d%s ---\n", niv, niv == 0 ? " (raiz)" : "");
            nivel_atual = niv;
        }
        printf("Pagina %d  (%d chave%s)\n  Chaves : ", num, p.n, p.n == 1 ? "" : "s");
        print_lista_int(p.chaves, p.n);
        printf("\n  Offsets: [");
        for (int i = 0; i < p.n; i++) printf("%s%d", i ? " " : "", p.offsets[i]);
        printf("]\n");

        if (p.folha) {
            printf("  Folha\n");
        } else {
            printf("  Filhos : ");
            print_lista_int(p.filhos, p.n + 1);
            printf("\n");
            for (int i = 0; i <= p.n; i++) { fila[fim] = p.filhos[i]; nivel[fim] = niv + 1; fim++; }
        }
    }
    printf("\nAltura: %d nivel(is)\n", nivel_atual + 1);
    free(fila);
    free(nivel);
}

/* ----- CHECK: verifica as invariantes da arvore e a consistencia com o .dat ----- */

typedef struct { int ok; int prof_folha; long chaves; } Verif;

static void verificar_rec(Banco *db, int num, int eh_raiz, long long lo, long long hi,
                          int prof, Verif *v) {
    if (num < 0 || num >= db->cab.num_paginas) {
        printf("  ERRO: referencia para pagina invalida (%d)\n", num);
        v->ok = 0;
        return;
    }
    Pagina p;
    ler_pagina(db, num, &p);

    if (p.n < 0 || p.n > MAX_CHAVES || (!eh_raiz && p.n < MIN_CHAVES) || (eh_raiz && p.n < 1)) {
        printf("  ERRO: pagina %d com %d chaves fora dos limites\n", num, p.n);
        v->ok = 0;
        if (p.n < 0 || p.n > MAX_CHAVES) return;
    }
    for (int i = 0; i < p.n; i++) {
        if (p.chaves[i] <= lo || p.chaves[i] >= hi) {
            printf("  ERRO: chave %d fora do intervalo da pagina %d\n", p.chaves[i], num);
            v->ok = 0;
        }
        if (i > 0 && p.chaves[i - 1] >= p.chaves[i]) {
            printf("  ERRO: chaves fora de ordem na pagina %d\n", num);
            v->ok = 0;
        }
        Registro r;
        if (!ler_registro(db, p.offsets[i], &r) || r.id != p.chaves[i] || !r.ativo) {
            printf("  ERRO: chave %d aponta para registro invalido/removido\n", p.chaves[i]);
            v->ok = 0;
        }
        v->chaves++;
    }
    if (p.folha) {
        if (v->prof_folha < 0) v->prof_folha = prof;
        else if (v->prof_folha != prof) {
            printf("  ERRO: folhas em profundidades diferentes (pagina %d)\n", num);
            v->ok = 0;
        }
        return;
    }
    for (int i = 0; i <= p.n; i++)
        verificar_rec(db, p.filhos[i], 0,
                      i == 0 ? lo : p.chaves[i - 1],
                      i == p.n ? hi : p.chaves[i], prof + 1, v);
}

static void cmd_check(Banco *db) {
    Verif v = { 1, -1, 0 };
    if (db->cab.raiz != NIL)
        verificar_rec(db, db->cab.raiz, 1, LLONG_MIN, LLONG_MAX, 0, &v);

    long ativos = 0;                                     /* registros ativos no .dat */
    Registro r;
    rewind(db->dat);
    while (fread(&r, sizeof r, 1, db->dat) == 1) if (r.ativo) ativos++;

    if (v.chaves != ativos) {
        printf("  ERRO: indice tem %ld chave(s), mas o .dat tem %ld registro(s) ativo(s)\n",
               v.chaves, ativos);
        v.ok = 0;
    }
    if (v.ok) printf("OK: %ld chave(s), altura %d, indice consistente com o .dat.\n",
                     v.chaves, v.prof_folha + 1);
    else printf("FALHA na verificacao de integridade.\n");
}

static void cmd_help(void) {
    printf("Comandos:\n"
           "  CREATE <nome>                       cria (ou abre, se ja existir) um banco\n"
           "  OPEN <nome>                         abre um banco existente\n"
           "  INSERT <id> \"<nome>\" \"<curso>\"      insere um registro\n"
           "  SELECT <id>                         busca pelo indice (Arvore B)\n"
           "  UPDATE <id> \"<nome>\" \"<curso>\"      altera nome e curso\n"
           "  DELETE <id>                         remove do indice e marca ativo=0\n"
           "  LIST                                lista registros ativos do .dat\n"
           "  SHOW INDEX                          mostra as paginas da Arvore B\n"
           "  CHECK                               verifica a integridade do indice\n"
           "  TRACE ON|OFF                        liga/desliga mensagens de split etc.\n"
           "  EXIT                                encerra\n");
}

/* ================================================================== */
/* 9. Laco principal                                                   */
/* ================================================================== */
