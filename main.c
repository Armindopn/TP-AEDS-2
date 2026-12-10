int main(int argc, char **argv) {
    Banco db;
    memset(&db, 0, sizeof db);

    if (argc > 1) cmd_create(&db, argv[1], 1);           /* abre automaticamente */

    printf("MiniDB - Arvore B (ORDEM %d). Digite HELP para ver os comandos.\n", ORDEM);

    char linha[1024];
    for (;;) {
        printf("minidb> ");
        fflush(stdout);
        if (!fgets(linha, sizeof linha, stdin)) break;

        char *tok[8];
        int n = tokenizar(linha, tok, 8);
        if (n < 0) { printf("Erro de sintaxe (aspas nao fechadas ou argumentos demais).\n"); continue; }
        if (n == 0) continue;

        if (igual_ci(tok[0], "EXIT")) break;
        else if (igual_ci(tok[0], "HELP")) cmd_help();
        else if (igual_ci(tok[0], "TRACE") && n == 2) g_trace = igual_ci(tok[1], "ON");
        else if (igual_ci(tok[0], "CREATE") && n == 2) cmd_create(&db, tok[1], 0);
        else if (igual_ci(tok[0], "OPEN") && n == 2) cmd_create(&db, tok[1], 1);
        else if (igual_ci(tok[0], "INSERT")) { if (exige_banco(&db)) cmd_insert(&db, tok, n); }
        else if (igual_ci(tok[0], "SELECT")) { if (exige_banco(&db)) cmd_select(&db, tok, n); }
        else if (igual_ci(tok[0], "UPDATE")) { if (exige_banco(&db)) cmd_update(&db, tok, n); }
        else if (igual_ci(tok[0], "DELETE")) { if (exige_banco(&db)) cmd_delete(&db, tok, n); }
        else if (igual_ci(tok[0], "LIST"))   { if (exige_banco(&db)) cmd_list(&db); }
        else if (igual_ci(tok[0], "CHECK"))  { if (exige_banco(&db)) cmd_check(&db); }
        else if (igual_ci(tok[0], "SHOW") && n == 2 && igual_ci(tok[1], "INDEX")) {
            if (exige_banco(&db)) cmd_show_index(&db);
        }
        else printf("Comando desconhecido ou argumentos invalidos. Digite HELP.\n");
    }

    fechar_banco(&db);                                   /* grava o cabecalho final */
    printf("\nAte logo.\n");
    return 0;
}
