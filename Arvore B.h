#ifndef MINIDB_H
#define MINIDB_H

#include <stdio.h>               /* FILE, size_t, printf (usado pela macro TRACE) */

/* ================================================================== */
/* 1. Parametros da Arvore B                                           */
/* ================================================================== */

/* ORDEM pode ser alterada na compilacao: gcc -DORDEM=7 ... */
#ifndef ORDEM
#define ORDEM 5                         /* maximo de filhos por pagina */
#endif
#if ORDEM < 3
#error "ORDEM deve ser >= 3"
#endif

#define MAX_CHAVES (ORDEM - 1)              /* acima disso ocorre overflow   */
#define MIN_CHAVES (((ORDEM + 1) / 2) - 1)  /* abaixo disso ocorre underflow */
#define NIL        (-1)                     /* "nenhuma pagina" / arvore vazia */

#define NOME_MAX   60                       /* bytes do campo nome  (59 uteis) */
#define CURSO_MAX  60                       /* bytes do campo curso (59 uteis) */
#define MAGIC      "BTREEDB1"               /* identifica o .idx; exatamente 8 bytes */

/* ================================================================== */
/* 2. Estruturas gravadas em disco                                     */
/* ================================================================== */

/* Registro do arquivo .dat. Tamanho fixo: permite UPDATE no proprio lugar. */
typedef struct {
    int  id;                            /* chave do indice (nunca muda)          */
    int  ativo;                         /* 1 = valido, 0 = removido logicamente  */
    char nome[NOME_MAX];
    char curso[CURSO_MAX];
} Registro;

/* Cabecalho do .idx: tudo que e preciso para reabrir a arvore. */
typedef struct {
    char magic[8];                      /* identifica o formato do arquivo       */
    int  ordem;                         /* ORDEM usada ao criar (validacao)      */
    int  tam_pagina;                    /* sizeof(Pagina) usado ao criar         */
    int  raiz;                          /* numero da pagina raiz (NIL = vazia)   */
    int  num_paginas;                   /* paginas ja alocadas no arquivo        */
    int  livre;                         /* inicio da lista de paginas liberadas  */
} Cabecalho;

/*
 * Pagina da Arvore B. Os vetores tem UMA posicao a mais que o maximo, para
 * permitir o overflow em memoria antes do split. Em disco, nunca fica gravada
 * uma pagina com mais de MAX_CHAVES chaves.
 */
typedef struct {
    int n;                              /* quantidade de chaves em uso           */
    int folha;                          /* 1 se for folha                        */
    int chaves[ORDEM];                  /* chaves em ordem crescente             */
    int offsets[ORDEM];                 /* offsets[i] = posicao no .dat de chaves[i] */
    int filhos[ORDEM + 1];              /* numeros de pagina (NIL se folha)      */
} Pagina;

/* ================================================================== */
/* 3. Estado do banco aberto                                           */
/* ================================================================== */

typedef struct {
    FILE     *dat;                      /* arquivo de dados                      */
    FILE     *idx;                      /* arquivo de indice                     */
    Cabecalho cab;                      /* copia em memoria do cabecalho         */
    int       aberto;                   /* 1 se ha um banco aberto               */
    long      leituras;                 /* paginas lidas do .idx (estatistica)   */
    long      escritas;                 /* paginas gravadas no .idx              */
} Banco;

/* ================================================================== */
/* 4. Depuracao                                                        */
/* ================================================================== */

/* Se diferente de zero, TRACE imprime os eventos estruturais da arvore
 * (overflow, split, underflow, redistribuicao, concatenacao...). */
extern int g_trace;
#define TRACE(...) do { if (g_trace) printf(__VA_ARGS__); } while (0)

/* ================================================================== */
/* 5. Funcoes                                                          */
/* ================================================================== */

/* ----- Utilitarios ----- */

/* Imprime a mensagem em stderr e encerra o programa (erro fatal de E/S). */
void die(const char *msg);

/* Compara duas strings sem diferenciar maiusculas de minusculas (1 = iguais). */
int  igual_ci(const char *a, const char *b);

/* Divide a linha em palavras; "texto entre aspas" vira UMA palavra.
 * Modifica a linha. Retorna a quantidade de palavras ou -1 em erro. */
int  tokenizar(char *s, char *tok[], int max);

/* Converte texto em int. Retorna 1 se valido, 0 caso contrario. */
int  parse_int(const char *s, int *out);

/* Copia src em dst (capacidade cap) truncando se preciso; retorna 1 se truncou. */
int  copiar_str(char *dst, const char *src, size_t cap);

/* Retorna 1 se ha banco aberto; senao avisa o usuario e retorna 0. */
int  exige_banco(const Banco *db);

/* ----- E/S de paginas e cabecalho do .idx ----- */

void salvar_cabecalho(Banco *db);                        /* grava o cabecalho   */
void ler_pagina(Banco *db, int num, Pagina *p);          /* le a pagina num     */
void escrever_pagina(Banco *db, int num, Pagina *p);     /* grava a pagina num  */
void pagina_vazia(Pagina *p, int folha);                 /* inicializa a pagina */
int  alocar_pagina(Banco *db);                           /* reaproveita ou cria */
void liberar_pagina(Banco *db, int num);                 /* devolve a lista de livres */

/* ----- E/S de registros no .dat ----- */

int  ler_registro(Banco *db, int off, Registro *r);            /* 1 = ok */
int  escrever_registro(Banco *db, int off, const Registro *r); /* 1 = ok */
int  anexar_registro(Banco *db, const Registro *r);            /* devolve o offset */

/* ----- Arvore B (indice) ----- */

/* Busca pela arvore. Retorna o offset no .dat ou -1 se a chave nao existe.
 * Se trace != 0, imprime o caminho de paginas percorrido. */
int  buscar(Banco *db, int chave, int trace);

/* Insere (chave, offset): trata overflow, split, promocao e nova raiz. */
void btree_inserir(Banco *db, int chave, int off);

/* Remove a chave do indice: trata underflow, redistribuicao, concatenacao e
 * reducao da altura. Retorna 1 se removeu, 0 se a chave nao existia. */
int  btree_remover(Banco *db, int chave);

/* ----- Abrir, criar e fechar um banco ----- */

/* abrir_banco: 1 = aberto; 0 = nao existe; -1 = arquivos invalidos. */
int  abrir_banco(Banco *db, const char *nome);
int  criar_banco(Banco *db, const char *nome);           /* 1 = criado, 0 = erro */
void fechar_banco(Banco *db);                            /* grava o cabecalho e fecha */

/* ----- Comandos do pseudo-SQL ----- */

/* CREATE (somente_abrir = 0) e OPEN (somente_abrir = 1). */
void cmd_create(Banco *db, const char *nome, int somente_abrir);

/* Os comandos abaixo recebem as palavras do comando (tok) e a quantidade (n). */
void cmd_insert(Banco *db, char *tok[], int n);
void cmd_select(Banco *db, char *tok[], int n);
void cmd_update(Banco *db, char *tok[], int n);
void cmd_delete(Banco *db, char *tok[], int n);

void cmd_list(Banco *db);                                /* registros ativos do .dat   */
void cmd_show_index(Banco *db);                          /* estrutura da arvore        */
void cmd_check(Banco *db);                               /* integridade indice x .dat  */
void cmd_help(void);                                     /* lista os comandos          */

#endif /* MINIDB_H */
